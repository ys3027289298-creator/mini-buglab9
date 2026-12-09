/*
 * consread 八条验收标准综合套件。
 *
 *   标准1 按版本读到的必须是该版本当时的值（事故复现）
 *   标准2 版本不存在时读不到
 *   标准3 同一键写三次，三个版本各读到各自的值
 *   标准4 读一次 <= 50ns（本文件给出批量实测；严格硬门在
 *         tests/test_consread_perf.c 的 -O2 构建中判定）
 *   标准5 一百万个随机版本取值与写入历史对得上
 *   标准6 版本号 1..1,000,000 每档满足前三条
 *   标准7 键数 1..10,000 每档满足前两条
 *   标准8 版本按序写入与乱序写入结果一致
 *
 * 由 Makefile 以默认 ASan+UBSan 构建并运行（性能门在 sanitizer 构建下
 * 放宽为“不得退化成线性扫描”的 2000ns tripwire）；
 * tests/run_consread_accept.sh 另以 -O2 构建本文件，启用 50ns 硬门。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "consread.h"
#include "cr_test_util.h"

#define CR_VMAX_FULL 1000000u
#define CR_KMAX_FULL 10000
#define CR_RANDOM_READS 1000000

/* 标准 1/2/3：事故复现 + 缺失语义 + 三版本各自取值。 */
static void test_incident_basic(void) {
    printf("\n-- [1/3] 事故复现：旧版读到新版值 / 缺失读不到 / 三版本 --\n");
    crtab_t t;
    cr_init(&t);

    CR_CHECK(cr_put(&t, 1, 100, 1) == 1, "v1=100 write");
    CR_CHECK(cr_put(&t, 1, 200, 2) == 1, "v2=200 write");

    int v = 0;
    CR_CHECK(cr_get(&t, 1, 1, &v) == 1 && v == 100,
             "标准1: 按 v1 读必须是 100（旧实现返回 200）");
    CR_CHECK(cr_get(&t, 1, 2, &v) == 1 && v == 200, "标准1: v2 读到 200");

    CR_CHECK(cr_put(&t, 1, 300, 3) == 1, "v3=300 write");
    int want[3] = {100, 200, 300};
    for (unsigned ver = 1; ver <= 3; ver++) {
        v = -1;
        CR_CHECK(cr_get(&t, 1, ver, &v) == 1 && v == want[ver - 1],
                 "标准3: 同键三次写入后三版本各读各值");
    }

    int sentinel = 987654;
    CR_CHECK(cr_get(&t, 1, 4, &sentinel) == 0 && sentinel == 987654,
             "标准2: 不存在的版本返回 0 且不改 *val");
    CR_CHECK(cr_get(&t, 2, 1, &sentinel) == 0 && sentinel == 987654,
             "标准2: 不存在的键返回 0 且不改 *val");

    /* 空表同样读不到。 */
    crtab_t empty;
    cr_init(&empty);
    CR_CHECK(cr_get(&empty, 1, 1, &v) == 0, "标准2: 空表读不到任何版本");
    cr_destroy(&empty);

    /* 版本号 0 也是合法的 unsigned 版本（不应与“空槽”标记混淆）。 */
    CR_CHECK(cr_put(&t, 7, -42, 0) == 1, "ver0 write");
    CR_CHECK(cr_get(&t, 7, 0, &v) == 1 && v == -42, "ver0 reads its value");

    cr_destroy(&t);
}

/* 标准 8：有序 vs 乱序写入，全量结果一致。 */
static void test_order_equivalence(void) {
    printf("\n-- [8] 按序写入与乱序写入结果一致 --\n");

    /* 8a) 小而密的多键工作负载：64 键 x 256 版本，每键独立洗牌。 */
    enum { KEYS = 64, VERS = 256 };
    crtab_t asc, shuf;
    cr_init(&asc);
    cr_init(&shuf);
    uint32_t perm[VERS];
    for (unsigned k = 1; k <= KEYS; k++) {
        for (unsigned v = 1; v <= VERS; v++)
            CR_CHECK(cr_put(&asc, (int)k, cr_model_kv((int)k, v), v) == 1, "asc put");
        for (unsigned i = 0; i < VERS; i++) perm[i] = i + 1;
        cr_rng_t rng = { 0x12345678u ^ k * 2654435761u };
        for (unsigned i = VERS - 1; i > 0; i--) {
            unsigned j = cr_rng_next(&rng) % (i + 1);
            uint32_t tmp = perm[i]; perm[i] = perm[j]; perm[j] = tmp;
        }
        for (unsigned i = 0; i < VERS; i++) {
            unsigned v = perm[i];
            CR_CHECK(cr_put(&shuf, (int)k, cr_model_kv((int)k, v), v) == 1, "shuf put");
        }
    }
    for (unsigned k = 1; k <= KEYS; k++) {
        for (unsigned v = 1; v <= VERS; v++) {
            int va = 0, vb = 0;
            int ra = cr_get(&asc, (int)k, v, &va);
            int rb = cr_get(&shuf, (int)k, v, &vb);
            CR_CHECK(ra == 1 && rb == 1 && va == vb && va == cr_model_kv((int)k, v),
                     "标准8: 有序/乱序两库同一 (key,ver) 取值一致且等于历史");
        }
        int x;
        CR_CHECK(cr_get(&asc, (int)k, VERS + 1, &x) == 0, "有序库缺版本读不到");
        CR_CHECK(cr_get(&shuf, (int)k, VERS + 1, &x) == 0, "乱序库缺版本读不到");
    }
    cr_destroy(&asc);
    cr_destroy(&shuf);

    /* 8b) 单键 10 万版本的全乱序（首写版本号随机且通常很大，走稀疏哈希），
     *     与顺序写库逐版本比对。 */
    enum { BIG = 100000 };
    crtab_t a2, b2;
    cr_init(&a2);
    cr_init(&b2);
    uint32_t *p = (uint32_t *)malloc((size_t)BIG * sizeof(uint32_t));
    CR_CHECK(p != NULL, "shuffle perm alloc");
    if (p) {
        for (int i = 0; i < BIG; i++) p[i] = (uint32_t)i + 1;
        cr_rng_t rng = { 0xabcddcbau };
        for (int i = BIG - 1; i > 0; i--) {
            unsigned j = cr_rng_next(&rng) % (unsigned)(i + 1);
            uint32_t tmp = p[i]; p[i] = p[j]; p[j] = tmp;
        }
        for (unsigned v = 1; v <= (unsigned)BIG; v++)
            CR_CHECK(cr_put(&a2, 1, cr_model_ver(v), v) == 1, "big asc put");
        for (int i = 0; i < BIG; i++) {
            unsigned v = p[i];
            CR_CHECK(cr_put(&b2, 1, cr_model_ver(v), v) == 1, "big shuf put");
        }
        long mism = 0;
        for (unsigned v = 1; v <= (unsigned)BIG; v++) {
            int va = 0, vb = 0;
            int ra = cr_get(&a2, 1, v, &va);
            int rb = cr_get(&b2, 1, v, &vb);
            if (ra != 1 || rb != 1 || va != cr_model_ver(v) || vb != cr_model_ver(v) ||
                va != vb)
                mism++;
        }
        CR_CHECK(mism == 0, "标准8: 10 万版本全乱序与顺序写逐版一致");
        free(p);
    }
    cr_destroy(&a2);
    cr_destroy(&b2);
}

/* 标准 5：一百万个随机版本取值与写入历史对得上（两种布局）。 */
static void test_million_random(void) {
    printf("\n-- [5] 一百万次随机版本读取 vs 写入历史 --\n");

    /* 5a) 单键 100 万版本：影子历史数组 + 100 万次均匀随机读。 */
    enum { N = (int)CR_VMAX_FULL };
    crtab_t t;
    cr_init(&t);
    int *hist = (int *)malloc((size_t)(N + 1) * sizeof(int));
    CR_CHECK(hist != NULL, "history alloc 1M");
    if (hist) {
        for (int v = 1; v <= N; v++) {
            hist[v] = cr_model_ver((unsigned)v);
            CR_CHECK(cr_put(&t, 1, hist[v], (unsigned)v) == 1, "1M versions write");
        }
        cr_rng_t rng = { 0x5151deadu };
        long bad = 0;
        uint64_t t0 = cr_now_ns();
        for (long i = 0; i < CR_RANDOM_READS; i++) {
            unsigned v = (cr_rng_next(&rng) % (uint32_t)N) + 1u;
            int got = 0;
            if (cr_get(&t, 1, v, &got) != 1 || got != hist[v]) bad++;
        }
        uint64_t dt = cr_now_ns() - t0;
        printf("  5a single-key 1M: %ld random reads, mismatches=%ld, %.2f ns/read(avg)\n",
               (long)CR_RANDOM_READS, bad, (double)dt / (double)CR_RANDOM_READS);
        CR_CHECK(bad == 0, "标准5a: 100 万随机读全部与历史一致");
        free(hist);
    }
    cr_destroy(&t);

    /* 5b) 1000 键 x 1000 版本 = 100 万条记录，随机 (key,ver) 读。 */
    enum { K = 1000, V = 1000 };
    crtab_t g;
    cr_init(&g);
    int *gh = (int *)malloc((size_t)K * V * sizeof(int));
    CR_CHECK(gh != NULL, "grid history alloc");
    if (gh) {
        for (int k0 = 0; k0 < K; k0++) {
            int key = k0 + 1;
            for (int v = 1; v <= V; v++) {
                int val = cr_model_kv(key, (unsigned)v);
                gh[(size_t)k0 * V + (v - 1)] = val;
                CR_CHECK(cr_put(&g, key, val, (unsigned)v) == 1, "grid write");
            }
        }
        cr_rng_t rng = { 0xbeef0001u };
        long bad = 0;
        uint64_t t0 = cr_now_ns();
        for (long i = 0; i < CR_RANDOM_READS; i++) {
            int k0 = (int)(cr_rng_next(&rng) % K);
            unsigned v = (cr_rng_next(&rng) % V) + 1u;
            int got = 0;
            int want = gh[(size_t)k0 * V + (v - 1)];
            if (cr_get(&g, k0 + 1, v, &got) != 1 || got != want) bad++;
        }
        uint64_t dt = cr_now_ns() - t0;
        printf("  5b grid 1000x1000: %ld random reads, mismatches=%ld, %.2f ns/read(avg)\n",
               (long)CR_RANDOM_READS, bad, (double)dt / (double)CR_RANDOM_READS);
        CR_CHECK(bad == 0, "标准5b: 多键 100 万随机 (key,ver) 读全部与历史一致");
        free(gh);
    }
    cr_destroy(&g);
}

/* 标准 6：版本号 1..1,000,000 每档满足前三条。 */
static void test_version_ladder(void) {
    printf("\n-- [6] 版本数档位 1..1,000,000 --\n");

    /* 6a) 1..128 每一档都建一张全新表，逐版本核对 + 缺失档 + 三版本小键。 */
    for (unsigned n = 1; n <= 128; n++) {
        crtab_t t;
        cr_init(&t);
        for (unsigned v = 1; v <= n; v++)
            CR_CHECK(cr_put(&t, 1, cr_model_ver(v), v) == 1, "ladder small put");
        for (unsigned v = 1; v <= n; v++) {
            int got = 0;
            CR_CHECK(cr_get(&t, 1, v, &got) == 1 && got == cr_model_ver(v),
                     "标准6: 每个小档位的每个版本都对");
        }
        int x;
        CR_CHECK(cr_get(&t, 1, n + 1, &x) == 0, "标准2: 档位之上的版本读不到");
        /* 前三条之标准3：同表另一个键写三次，三版各对。 */
        CR_CHECK(cr_put(&t, 2, 11, 1) && cr_put(&t, 2, 22, 2) && cr_put(&t, 2, 33, 3),
                 "三版本写入");
        int e3[3] = {11, 22, 33};
        for (unsigned v = 1; v <= 3; v++) {
            int got = 0;
            CR_CHECK(cr_get(&t, 2, v, &got) == 1 && got == e3[v - 1],
                     "标准3: 每档下三版本各自正确");
        }
        cr_destroy(&t);
    }
    printf("  6a tiers n=1..128: each tier verified\n");

    /* 6b) 大档位里程碑：每档全新表，全量核对所有版本。 */
    static const unsigned tiers[] = {256, 1000, 10000, 100000, CR_VMAX_FULL};
    for (size_t ti = 0; ti < sizeof(tiers) / sizeof(tiers[0]); ti++) {
        unsigned n = tiers[ti];
        crtab_t t;
        cr_init(&t);
        for (unsigned v = 1; v <= n; v++)
            CR_CHECK(cr_put(&t, 1, cr_model_ver(v), v) == 1, "milestone put");
        long bad = 0;
        for (unsigned v = 1; v <= n; v++) {
            int got = 0;
            if (cr_get(&t, 1, v, &got) != 1 || got != cr_model_ver(v)) bad++;
        }
        int x;
        int miss_ok = cr_get(&t, 1, n + 1, &x) == 0;
        cr_stats_t st;
        cr_stats(&t, &st);
        printf("  6b tier n=%u: full-scan mismatches=%ld miss-next=%d "
               "keys=%llu versions=%llu dense=%llu sparse=%llu\n",
               n, bad, miss_ok, (unsigned long long)st.keys,
               (unsigned long long)st.versions, (unsigned long long)st.dense_keys,
               (unsigned long long)st.sparse_keys);
        CR_CHECK(bad == 0, "标准6: 大档位全量版本取值正确");
        CR_CHECK(miss_ok, "标准2: 大档位 n+1 不存在");
        cr_destroy(&t);
    }

    /* 6c) 单表从版本 1 一路写到 1,000,000：每一步核对本版与下一版缺失，
     *     里程碑处全量扫描——字面意义的“版本号从一改到一百万每一档”。 */
    crtab_t sweep;
    cr_init(&sweep);
    static const unsigned milestones[] = {100, 1000, 10000, 100000, CR_VMAX_FULL};
    size_t mi = 0;
    for (unsigned n = 1; n <= CR_VMAX_FULL; n++) {
        CR_CHECK(cr_put(&sweep, 1, cr_model_ver(n), n) == 1, "incremental put");
        int got = 0;
        if (cr_get(&sweep, 1, n, &got) != 1 || got != cr_model_ver(n))
            CR_CHECK(0, "标准6: 增量 sweep 当前版本错误");
        int x;
        if (cr_get(&sweep, 1, n + 1, &x) != 0)
            CR_CHECK(0, "标准2: 增量 sweep 未来版本不应可读");
        if (mi < sizeof(milestones) / sizeof(milestones[0]) && n == milestones[mi]) {
            long bad = 0;
            for (unsigned v = 1; v <= n; v++) {
                int g = 0;
                if (cr_get(&sweep, 1, v, &g) != 1 || g != cr_model_ver(v)) bad++;
            }
            printf("  6c incremental sweep at n=%u: full scan mismatches=%ld\n", n, bad);
            CR_CHECK(bad == 0, "标准6: 增量 sweep 里程碑全量正确");
            mi++;
        }
    }
    cr_destroy(&sweep);
}

/* 标准 7：键数 1..10,000 每档满足前两条。 */
static void test_key_ladder(void) {
    printf("\n-- [7] 键数档位 1..10000 --\n");

    /* 7a) K=1..200 每档全新表：每键三版本 + 缺失版本。 */
    for (int kmax = 1; kmax <= 200; kmax++) {
        crtab_t t;
        cr_init(&t);
        for (int k = 1; k <= kmax; k++)
            for (unsigned v = 1; v <= 3; v++)
                CR_CHECK(cr_put(&t, k, k * 100 + (int)v, v) == 1, "key ladder put");
        for (int k = 1; k <= kmax; k++) {
            for (unsigned v = 1; v <= 3; v++) {
                int got = 0;
                CR_CHECK(cr_get(&t, k, v, &got) == 1 && got == k * 100 + (int)v,
                         "标准7: 每键每版本正确");
            }
            int x;
            CR_CHECK(cr_get(&t, k, 9, &x) == 0, "标准2: 键的缺失版本读不到");
            CR_CHECK(cr_get(&t, k + 100000, 1, &x) == 0, "标准2: 不存在的键读不到");
        }
        cr_destroy(&t);
    }
    printf("  7a key tiers k=1..200: each tier verified\n");

    /* 7b) 单表键数从 1 增到 10,000，每步核对新键，里程碑全量核对。 */
    crtab_t t;
    cr_init(&t);
    static const int milestones[] = {100, 1000, 5000, CR_KMAX_FULL};
    size_t mi = 0;
    for (int k = 1; k <= CR_KMAX_FULL; k++) {
        for (unsigned v = 1; v <= 3; v++)
            CR_CHECK(cr_put(&t, k, k * 100 + (int)v, v) == 1, "key sweep put");
        for (unsigned v = 1; v <= 3; v++) {
            int got = 0;
            if (cr_get(&t, k, v, &got) != 1 || got != k * 100 + (int)v)
                CR_CHECK(0, "标准7: 增量键当前版本错误");
        }
        int x;
        if (cr_get(&t, k, 9, &x) != 0) CR_CHECK(0, "标准2: 增量键缺失版本可读");
        if (mi < sizeof(milestones) / sizeof(milestones[0]) && k == milestones[mi]) {
            long bad = 0;
            for (int kk = 1; kk <= k; kk++)
                for (unsigned v = 1; v <= 3; v++) {
                    int g = 0;
                    if (cr_get(&t, kk, v, &g) != 1 || g != kk * 100 + (int)v) bad++;
                }
            cr_stats_t st;
            cr_stats(&t, &st);
            printf("  7b key sweep at k=%d: full scan mismatches=%ld keys=%llu\n",
                   k, bad, (unsigned long long)st.keys);
            CR_CHECK(bad == 0, "标准7: 键数里程碑全量正确");
            mi++;
        }
    }
    cr_destroy(&t);
}

/* 标准 4：50ns 读性能（批量均值，多轮取分布；严格门见 perf 专用程序）。 */
static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void test_perf_report(void) {
    printf("\n-- [4] 读延迟测量（100 万版本稠密表，随机访问）--\n");
    enum { N = (int)CR_VMAX_FULL, ITERS = 2000000, ROUNDS = 7 };
    crtab_t t;
    cr_init(&t);
    for (int v = 1; v <= N; v++) cr_put(&t, 1, cr_model_ver((unsigned)v), (unsigned)v);

    uint32_t *seq = (uint32_t *)malloc((size_t)ITERS * sizeof(uint32_t));
    CR_CHECK(seq != NULL, "perf seq alloc");
    if (!seq) { cr_destroy(&t); return; }
    cr_rng_t rng = { 0xc0ffee11u };
    for (int i = 0; i < ITERS; i++) seq[i] = cr_rng_next(&rng) % (uint32_t)N + 1u;

    long sink = 0;
    for (int w = 0; w < 200000; w++) {
        int val = 0;
        cr_get(&t, 1, seq[w % ITERS], &val);
        sink += val;
    }

    double rounds[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        uint64_t a = cr_now_ns();
        for (int i = 0; i < ITERS; i++) {
            int val = 0;
            if (cr_get(&t, 1, seq[i], &val)) sink += val;
        }
        uint64_t dt = cr_now_ns() - a;
        rounds[r] = (double)dt / (double)ITERS;
    }
    double sorted[ROUNDS];
    memcpy(sorted, rounds, sizeof(rounds));
    qsort(sorted, ROUNDS, sizeof(double), cmp_double);
    double rmin = sorted[0], rmed = sorted[ROUNDS / 2], rmax = sorted[ROUNDS - 1];
    printf("  random-read ns/call batch rounds: min=%.2f median=%.2f max=%.2f "
           "(gate 50ns -O2; sanitizer tripwire 2000ns; sink=%ld)\n",
           rmin, rmed, rmax, sink);

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    const double limit = 2000.0;
    const char *build = "sanitizer";
#else
    const double limit = 50.0;
    const char *build = "optimized";
#endif
    CR_CHECK(rmed <= limit, "标准4: 中位数每次读 <= 预算（-O2 严格 50ns）");
    printf("  perf gate(%s): median=%.2fns limit=%.0fns -> %s\n", build, rmed, limit,
           rmed <= limit ? "PASS" : "FAIL");

    free(seq);
    cr_destroy(&t);
}

int main(void) {
    printf("======== consread acceptance: 8 criteria (uid task) ========\n");
    test_incident_basic();
    test_order_equivalence();
    test_million_random();
    test_version_ladder();
    test_key_ladder();
    test_perf_report();
    return cr_report_summary("test_consread_accept");
}
