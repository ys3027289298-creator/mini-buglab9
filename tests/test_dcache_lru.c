#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "dcache.h"
#include "dc_workload.h"

/*
 * dcache 验收判据的正确性部分（性能数字见 tests/bench_dcache.c）：
 *   1. 表满后淘汰最久未查（LRU 表尾）；
 *   2. 刚查过的条目不被挤掉（含“最早加入但被反复查询”的缺陷场景）；
 *   3. 压测命中率 >= 0.85（容量 16..1_000_000 每一档）；
 *   4. 新加进去的条目立刻查得到；
 *   7. 容量从 16 改到 1_000_000，每档都满足前四条；
 *   8. 连续加 20 万条后，最近使用的那些都还在（两种容量形态）。
 * 任何一条失败都会让进程以非零码退出（make run / scripts/verify.sh 都能抓到）。
 */

static int g_failures = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            printf("  [FAIL] %s:%d: ", __FILE__, __LINE__);                    \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
            g_failures++;                                                      \
        }                                                                      \
    } while (0)

static uint64_t hits_of(dctab_t *t, const char *key) {
    dc_row_t *rows = (dc_row_t *)calloc(t->cap ? t->cap : 1, sizeof(dc_row_t));
    uint64_t h = UINT64_MAX;
    if (rows) {
        uint32_t n = dc_snapshot(t, rows, t->cap);
        for (uint32_t i = 0; i < n; ++i)
            if (strcmp(rows[i].name, key) == 0) h = rows[i].hits;
        free(rows);
    }
    return h;
}

static int snap_has(const dc_row_t *rows, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; ++i)
        if (strcmp(rows[i].name, name) == 0) return 1;
    return 0;
}

/* ---- T1: 小规模精确验证淘汰的就是 LRU 表尾 ----------------------------- */
static void test_exact_lru(void) {
    printf("T1 exact LRU victim order (cap=4)\n");
    dctab_t t;
    CHECK(dc_init_cap(&t, 4), "init cap4");
    dc_add(&t, "k0", 0); dc_add(&t, "k1", 1);
    dc_add(&t, "k2", 2); dc_add(&t, "k3", 3); /* MRU->LRU: k3 k2 k1 k0 */

    int ino = -1;
    CHECK(dc_lookup(&t, "k0", &ino) == 1 && ino == 0, "query oldest k0"); /* -> k0 k3 k2 k1 */
    CHECK(dc_add(&t, "k4", 4) == 1, "add k4 new");                     /* 淘汰表尾 k1 */

    dc_row_t rows[4];
    uint32_t n = dc_snapshot(&t, rows, 4);
    CHECK(n == 4, "snapshot 4");
    CHECK(strcmp(rows[0].name, "k4") == 0, "head k4");
    CHECK(strcmp(rows[3].name, "k2") == 0, "tail k2 after k1 evicted");
    CHECK(!snap_has(rows, n, "k1"), "k1 evicted");
    CHECK(snap_has(rows, n, "k0") && snap_has(rows, n, "k3") && snap_has(rows, n, "k4"),
          "k0/k3/k4 present");
    CHECK(hits_of(&t, "k0") == 1, "k0 hit count ==1");

    CHECK(dc_lookup(&t, "k2", &ino) == 1, "touch current tail k2"); /* -> k2 k4 k0 k3 */
    dc_add(&t, "k5", 5);                                              /* 淘汰表尾 k3 */
    n = dc_snapshot(&t, rows, 4);
    CHECK(strcmp(rows[0].name, "k5") == 0, "head k5");
    CHECK(strcmp(rows[3].name, "k0") == 0, "tail k0 (k3 gone)");
    CHECK(!snap_has(rows, n, "k3"), "k3 must be evicted now");
    CHECK(!snap_has(rows, n, "k1"), "k1 still evicted");
    CHECK(snap_has(rows, n, "k0") && snap_has(rows, n, "k2") && snap_has(rows, n, "k4")
          && snap_has(rows, n, "k5"), "survivors present");
    dc_stats_t st; dc_get_stats(&t, &st);
    CHECK(st.evictions == 2, "evictions==2, got %llu", (unsigned long long)st.evictions);
    dc_destroy(&t);
}

/* ---- T2: 缺陷报告原场景回归（cap=16，最早的 f0..f3 被反复查） ---------- */
static void test_bug_regression(void) {
    printf("T2 bug-report regression: oldest-but-frequently-queried survive\n");
    dctab_t t;
    dc_init(&t); /* DC=16 */
    char nm[16];
    for (int i = 0; i < 16; ++i) { snprintf(nm, sizeof nm, "f%d", i); dc_add(&t, nm, i); }
    /* 最早加入的 f0..f3 刚被查过 5 次 */
    for (int round = 0; round < 5; ++round)
        for (int i = 0; i < 4; ++i) {
            snprintf(nm, sizeof nm, "f%d", i);
            int ino = -1;
            CHECK(dc_lookup(&t, nm, &ino) == 1, "hot f%d hit", i);
            CHECK(ino == i, "f%d ino", i);
        }
    for (int i = 0; i < 4; ++i) {
        snprintf(nm, sizeof nm, "f%d", i);
        CHECK(hits_of(&t, nm) == 5, "f%d hits==5", i);
    }
    /* 之后连续加入 f16..f19（旧实现全部堆在 e[15]，f16..f18 立刻丢失） */
    for (int i = 16; i < 20; ++i) {
        snprintf(nm, sizeof nm, "f%d", i);
        CHECK(dc_add(&t, nm, i) == 1, "add f%d", i);
    }
    int ino = -1;
    for (int i = 0; i < 4; ++i) { /* 刚查过好几次的最早条目：必须都在 */
        snprintf(nm, sizeof nm, "f%d", i);
        CHECK(dc_lookup(&t, nm, &ino) == 1, "REGRESSION: frequently-queried f%d survives", i);
    }
    for (int i = 8; i < 16; ++i) { /* 未轮到淘汰的中间条目 */
        snprintf(nm, sizeof nm, "f%d", i);
        CHECK(dc_lookup(&t, nm, &ino) == 1, "f%d survives", i);
    }
    for (int i = 4; i < 8; ++i) { /* LRU 顺序上最久未查的 f4..f7 被挤掉 */
        snprintf(nm, sizeof nm, "f%d", i);
        CHECK(dc_lookup(&t, nm, &ino) == 0, "LRU victim f%d evicted", i);
    }
    for (int i = 16; i < 20; ++i) { /* 新加的每一条都查得到 */
        snprintf(nm, sizeof nm, "f%d", i);
        CHECK(dc_lookup(&t, nm, &ino) == 1 && ino == i, "new f%d queryable", i);
    }
    dc_destroy(&t);
}

/* ---- T3: 每个容量档的精确 LRU 淘汰与“刚查过不被挤掉” ------------------ */
static void test_tier_lru(uint32_t cap) {
    dctab_t t;
    CHECK(dc_init_cap(&t, cap), "init cap=%u", cap);
    char key[40];
    for (uint32_t k = 0; k < cap; ++k) { dcw_wkey(key, sizeof key, k); dc_add(&t, key, (int)k); }

    /* 被反复查询的老条目集合（与压测同一热集尺寸规则） */
    uint32_t R = dcw_hot_size(cap);
    for (int round = 0; round < 8; ++round)
        for (uint32_t k = 0; k < R; ++k) {
            dcw_wkey(key, sizeof key, k);
            int ino = -1;
            CHECK(dc_lookup(&t, key, &ino) == 1, "cap=%u hot w%u hit", cap, k);
        }

    /* 加入 cap-R 个全新键：应恰好淘汰从未被查的 w_R..w_{cap-1} */
    uint32_t E = cap - R;
    for (uint32_t j = 0; j < E; ++j) {
        snprintf(key, sizeof key, "/x/x%08u", j);
        dc_add(&t, key, 900000 + (int)j);
    }

    /* 用快照做无副作用断言（lookup 本身会改变 LRU 顺序） */
    dc_row_t *rows = (dc_row_t *)calloc(cap, sizeof(dc_row_t));
    CHECK(rows != NULL, "snapshot alloc");
    uint32_t n = dc_snapshot(&t, rows, cap);
    CHECK(n == cap, "cap=%u snapshot n==cap got %u", cap, n);

    for (uint32_t k = 0; k < R; ++k) {
        dcw_wkey(key, sizeof key, k);
        CHECK(snap_has(rows, n, key), "cap=%u recent w%u survives", cap, k);
    }
    dcw_wkey(key, sizeof key, R);
    CHECK(!snap_has(rows, n, key), "cap=%u w_R (oldest untouched) evicted", cap);
    dcw_wkey(key, sizeof key, cap - 1);
    CHECK(!snap_has(rows, n, key), "cap=%u w_{cap-1} evicted", cap);
    snprintf(key, sizeof key, "/x/x%08u", 0u);
    CHECK(snap_has(rows, n, key), "cap=%u x0 present", cap);
    snprintf(key, sizeof key, "/x/x%08u", E - 1u);
    CHECK(snap_has(rows, n, key), "cap=%u x_{E-1} present", cap);
    /* 顺序：表头 MRU 是最新加入的 x_{E-1}，表尾 LRU 是被反复查但最久未触的 w0 */
    CHECK(strcmp(rows[0].name, key) == 0, "cap=%u MRU head == newest x", cap);
    dcw_wkey(key, sizeof key, 0);
    CHECK(strcmp(rows[n - 1].name, key) == 0, "cap=%u LRU tail == w0", cap);
    free(rows);

    /* 再加入一条：表尾 w0 成为淘汰者，w1 成为新的 LRU 表尾 */
    dc_add(&t, "/x/last", 1);
    rows = (dc_row_t *)calloc(cap, sizeof(dc_row_t));
    n = dc_snapshot(&t, rows, cap);
    dcw_wkey(key, sizeof key, 0);
    CHECK(!snap_has(rows, n, key), "cap=%u least-recent w0 evicted after one more add", cap);
    dcw_wkey(key, sizeof key, 1);
    CHECK(snap_has(rows, n, key), "cap=%u w1 survives as new LRU tail", cap);
    CHECK(strcmp(rows[0].name, "/x/last") == 0, "cap=%u new key at MRU head", cap);
    CHECK(strcmp(rows[n - 1].name, key) == 0, "cap=%u new LRU tail == w1", cap);
    CHECK(dc_size(&t) == cap, "cap=%u size stays at cap", cap);
    free(rows);
    dc_destroy(&t);
}

/* ---- T4: 每档容量的压测命中率 >= 0.85 + 热集存活 + 新键可见 ----------- */
static void test_tier_hitrate(uint32_t cap) {
    dctab_t t;
    CHECK(dc_init_cap(&t, cap), "stress init cap=%u", cap);
    char key[40];
    for (uint32_t k = 0; k < cap; ++k) { dcw_wkey(key, sizeof key, k); dc_add(&t, key, (int)k); }

    uint32_t H = dcw_hot_size(cap);
    /* 最早加入的 w_0..w_{H-1} 被反复查询（缺陷报告中的那批条目） */
    for (int round = 0; round < 8; ++round)
        for (uint32_t k = 0; k < H; ++k) {
            dcw_wkey(key, sizeof key, k);
            int ino = -1;
            CHECK(dc_lookup(&t, key, &ino) == 1, "cap=%u phase hot w%u", cap, k);
        }

    dcw_stress_cfg_t cfg = { .ops = 200000, .cap = cap, .hot = H, .seed = 0xDCAFE123ULL ^ cap };
    double rate = dcw_stress(&t, &cfg);

    uint32_t alive = 0;
    for (uint32_t k = 0; k < H; ++k) {
        dcw_wkey(key, sizeof key, k);
        int ino;
        if (dc_lookup(&t, key, &ino) == 1) alive++;
    }
    snprintf(key, sizeof key, "/check/visible-%u", cap);
    int ino = -1;
    CHECK(dc_add(&t, key, 4242) == 1, "cap=%u check add", cap);
    CHECK(dc_lookup(&t, key, &ino) == 1 && ino == 4242, "cap=%u newly added visible", cap);

    dc_stats_t st; dc_get_stats(&t, &st);
    printf("  TIER cap=%-7u hit_rate=%.4f (hits=%llu/lookups=%llu) hot_alive=%u/%u evict=%llu\n",
           cap, rate, (unsigned long long)st.hits, (unsigned long long)st.lookups,
           alive, H, (unsigned long long)st.evictions);
    CHECK(rate >= 0.85, "cap=%u hit_rate %.4f < 0.85", cap, rate);
    CHECK(alive == H, "cap=%u hot set %u/%u survived churn", cap, alive, H);
    dc_destroy(&t);
}

/* ---- T5: 连续 20 万条加入后的“最近使用”留存 --------------------------- */
static void test_200k_stream(void) {
    printf("T5 consecutive 200000 adds\n");
    /* 形态 A：容量 1_000_000 >= 20 万，一条都不淘汰，20 万全在 */
    {
        dctab_t t;
        CHECK(dc_init_cap(&t, DC_CAP_MAX), "init 1M");
        char key[40];
        for (uint64_t i = 0; i < 200000; ++i) { dcw_k200k(key, sizeof key, i); dc_add(&t, key, (int)i); }
        CHECK(dc_size(&t) == 200000, "A size==200000");
        uint64_t ok = 0;
        for (uint64_t i = 0; i < 200000; ++i) {
            dcw_k200k(key, sizeof key, i);
            int ino;
            if (dc_lookup(&t, key, &ino) == 1 && ino == (int)i) ok++;
        }
        printf("  STREAM200K-A cap=1000000 all_present=%llu/200000\n",
               (unsigned long long)ok);
        CHECK(ok == 200000, "A: all 200k recent entries present");
        dc_destroy(&t);
    }
    /* 形态 B：容量 4096 的小缓存连续灌 20 万，最近加入的最后 4096 条全在，
       最早的已按 LRU 淘汰 —— “最近用的那些都还在”的严格窗口解释 */
    {
        dctab_t t;
        CHECK(dc_init_cap(&t, 4096), "init 4096");
        char key[40];
        for (uint64_t i = 0; i < 200000; ++i) { dcw_k200k(key, sizeof key, i); dc_add(&t, key, (int)(i & 0x7fffffff)); }
        CHECK(dc_size(&t) == 4096, "B size==4096");
        dc_stats_t st; dc_get_stats(&t, &st);
        CHECK(st.evictions == 195904, "B evictions==195904 got %llu",
              (unsigned long long)st.evictions);
        uint64_t ok = 0;
        for (uint64_t i = 195904; i < 200000; ++i) {
            dcw_k200k(key, sizeof key, i);
            int ino;
            if (dc_lookup(&t, key, &ino) == 1) ok++;
        }
        dcw_k200k(key, sizeof key, 0);
        int ino;
        CHECK(dc_lookup(&t, key, &ino) == 0, "B oldest stream key evicted");
        printf("  STREAM200K-B cap=4096 last_window_present=%llu/4096\n",
               (unsigned long long)ok);
        CHECK(ok == 4096, "B: last 4096 most-recent inserts all present");
        dc_destroy(&t);
    }
}

int main(void) {
    test_exact_lru();
    test_bug_regression();

    static const uint32_t tiers[] = {16, 32, 64, 128, 256, 512, 1024,
                                     4096, 16384, 65536, 262144, 1000000};
    for (size_t i = 0; i < sizeof tiers / sizeof tiers[0]; ++i) {
        printf("T3 tier LRU cap=%u\n", tiers[i]);
        test_tier_lru(tiers[i]);
    }
    for (size_t i = 0; i < sizeof tiers / sizeof tiers[0]; ++i) {
        printf("T4 tier stress cap=%u\n", tiers[i]);
        test_tier_hitrate(tiers[i]);
    }
    test_200k_stream();

    if (g_failures == 0) {
        printf("\nDCACHE_LRU_TEST_OK: all acceptance criteria 1-4,7,8 verified\n");
        return 0;
    }
    printf("\nDCACHE_LRU_TEST_FAIL: %d check(s) failed\n", g_failures);
    return 1;
}
