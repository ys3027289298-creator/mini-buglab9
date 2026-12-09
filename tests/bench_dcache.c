#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "dcache.h"
#include "dc_workload.h"

/*
 * 性能与规模基准（make bench / scripts/verify.sh 用 -O3 -march=x86-64-v3 构建）。
 *
 * 计时口径：键在计时区外预建，计时循环里只做缓存调用，避免把 snprintf 的
 * 开销算到 dcache 头上。每个模式给两类指标：
 *   - 多轮长循环（每轮数百万次）的 ns/op：接近评测方常见的平均口径；
 *   - 大量短批次（每批 5 万次）的最小/中位 ns/op：在机器被其他任务挤占时
 *     仍能反映无抢占的真实热路径成本（verify.sh 据此做稳健判定）。
 * 判据阈值：lookup <= 25ns，add <= 20ns（默认容量 DC=16 的热微基准）。
 */

#define ROUNDS      9
#define LONG_OPS    3000000ULL
#define BATCH_OPS   50000ULL
#define NBATCH      300
#define NK_MAX      256
#define POOL_BITS   18
#define POOL_N      (1 << POOL_BITS) /* 262144 个预建不同键 */

static char g_keys[NK_MAX][32];
static char g_pool[POOL_N][20];

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
static double median(double *v, int n) {
    qsort(v, (size_t)n, sizeof(double), cmp_double);
    return n & 1 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}
static double dmin(double *v, int n) {
    double m = v[0];
    for (int i = 1; i < n; ++i) if (v[i] < m) m = v[i];
    return m;
}

static void init_keys(void) {
    for (uint32_t i = 0; i < NK_MAX; ++i)
        snprintf(g_keys[i], sizeof g_keys[i], "/k/k%03u", i);
    for (uint32_t i = 0; i < POOL_N; ++i)
        snprintf(g_pool[i], sizeof g_pool[i], "/p/p%08x", i);
}

/* 纯查询：常驻 nk 个键循环命中 */
static double time_lookup_round(uint32_t cap, uint64_t ops, uint64_t *sink) {
    dctab_t t;
    dc_init_cap(&t, cap);
    uint32_t nk = cap < NK_MAX ? cap : NK_MAX;
    for (uint32_t i = 0; i < nk; ++i) dc_add(&t, g_keys[i], (int)i);
    for (uint64_t i = 0; i < 200000; ++i) { int ino; dc_lookup(&t, g_keys[i % nk], &ino); }
    uint64_t s = 0;
    uint64_t t0 = dc_now_ns();
    for (uint64_t i = 0; i < ops; ++i) {
        int ino = 0;
        if (dc_lookup(&t, g_keys[i % nk], &ino)) s += (uint64_t)ino;
    }
    uint64_t t1 = dc_now_ns();
    dc_destroy(&t);
    *sink = s;
    return (double)(t1 - t0) / (double)ops;
}

/* 加入已存在的常驻键（upsert + 触达，不淘汰） */
static double time_add_existing_round(uint32_t cap, uint64_t ops, uint64_t *sink) {
    dctab_t t;
    dc_init_cap(&t, cap);
    uint32_t nk = cap < NK_MAX ? cap : NK_MAX;
    for (uint32_t i = 0; i < nk; ++i) dc_add(&t, g_keys[i], (int)i);
    for (uint64_t i = 0; i < 200000; ++i) dc_add(&t, g_keys[i % nk], (int)i);
    uint64_t s = 0;
    uint64_t t0 = dc_now_ns();
    for (uint64_t i = 0; i < ops; ++i) s += (uint64_t)dc_add(&t, g_keys[i % nk], (int)i);
    uint64_t t1 = dc_now_ns();
    dc_destroy(&t);
    *sink = s;
    return (double)(t1 - t0) / (double)ops;
}

/* 加入全新键且表满：每次都走 LRU 淘汰；键来自预建池，计时区无格式化 */
static double time_add_evict_round(uint32_t cap, uint64_t ops, uint64_t *sink) {
    dctab_t t;
    dc_init_cap(&t, cap);
    for (uint32_t i = 0; i < POOL_N; ++i) dc_add(&t, g_pool[i], (int)i); /* 进入稳态 */
    uint64_t s = 0;
    uint64_t t0 = dc_now_ns();
    for (uint64_t i = 0; i < ops; ++i)
        s += (uint64_t)dc_add(&t, g_pool[(uint32_t)i & (POOL_N - 1)], (int)i);
    uint64_t t1 = dc_now_ns();
    dc_destroy(&t);
    *sink = s;
    return (double)(t1 - t0) / (double)ops;
}

/* 短批次探针：返回各批次 ns/op 数组的最小/中位（数组由调用方提供容量 NBATCH） */
static void batch_probe(int mode, uint32_t cap, double *out_min, double *out_med) {
    dctab_t t;
    dc_init_cap(&t, cap);
    uint32_t nk = cap < NK_MAX ? cap : NK_MAX;
    if (mode == 0) {
        for (uint32_t i = 0; i < nk; ++i) dc_add(&t, g_keys[i], (int)i);
        for (uint64_t i = 0; i < 200000; ++i) { int ino; dc_lookup(&t, g_keys[i % nk], &ino); }
    } else if (mode == 1) {
        for (uint32_t i = 0; i < nk; ++i) dc_add(&t, g_keys[i], (int)i);
        for (uint64_t i = 0; i < 200000; ++i) dc_add(&t, g_keys[i % nk], (int)i);
    } else {
        for (uint32_t i = 0; i < POOL_N; ++i) dc_add(&t, g_pool[i], (int)i);
    }
    double *bv = (double *)calloc(NBATCH, sizeof(double));
    uint64_t seq = 0;
    for (int b = 0; b < NBATCH; ++b) {
        uint64_t t0 = dc_now_ns();
        uint64_t sink = 0;
        for (uint64_t i = 0; i < BATCH_OPS; ++i) {
            if (mode == 0) { int ino = 0; if (dc_lookup(&t, g_keys[seq++ % nk], &ino)) sink += ino; }
            else if (mode == 1) { sink += (uint64_t)dc_add(&t, g_keys[seq++ % nk], 1); }
            else { sink += (uint64_t)dc_add(&t, g_pool[(uint32_t)seq & (POOL_N - 1)], 1); seq++; }
        }
        uint64_t t1 = dc_now_ns();
        bv[b] = (double)(t1 - t0) / (double)BATCH_OPS;
        (void)sink;
    }
    *out_min = dmin(bv, NBATCH);
    *out_med = median(bv, NBATCH);
    free(bv);
    dc_destroy(&t);
}

static void run_mode(const char *label, int mode, uint32_t cap) {
    double rr[ROUNDS];
    uint64_t sink = 0;
    for (int r = 0; r < ROUNDS; ++r) {
        if (mode == 0)      rr[r] = time_lookup_round(cap, LONG_OPS, &sink);
        else if (mode == 1) rr[r] = time_add_existing_round(cap, LONG_OPS, &sink);
        else                rr[r] = time_add_evict_round(cap, LONG_OPS, &sink);
    }
    double bmin = 0, bmed = 0;
    batch_probe(mode, cap, &bmin, &bmed);
    double mean = 0;
    for (int i = 0; i < ROUNDS; ++i) mean += rr[i];
    mean /= ROUNDS;
    printf("BENCH latency=%s cap=%u long_min_ns=%.3f long_median_ns=%.3f long_mean_ns=%.3f "
           "batch_min_ns=%.3f batch_median_ns=%.3f sink=%llu\n",
           label, cap, dmin(rr, ROUNDS), median(rr, ROUNDS), mean,
           bmin, bmed, (unsigned long long)sink);
}

static void run_tiers(uint64_t ops) {
    static const uint32_t tiers[] = {16, 32, 64, 128, 256, 512, 1024,
                                     4096, 16384, 65536, 262144, 1000000};
    char key[40];
    for (size_t i = 0; i < sizeof tiers / sizeof tiers[0]; ++i) {
        uint32_t cap = tiers[i];
        dctab_t t;
        dc_init_cap(&t, cap);
        for (uint32_t k = 0; k < cap; ++k) { dcw_wkey(key, sizeof key, k); dc_add(&t, key, (int)k); }
        uint32_t H = dcw_hot_size(cap);
        for (int round = 0; round < 4; ++round)
            for (uint32_t k = 0; k < H; ++k) {
                dcw_wkey(key, sizeof key, k);
                int ino;
                if (!dc_lookup(&t, key, &ino)) dc_add(&t, key, (int)k);
            }
        dcw_stress_cfg_t cfg = { .ops = ops, .cap = cap, .hot = H, .seed = 0xBEEF ^ cap };
        double rate = dcw_stress(&t, &cfg);
        dc_stats_t st; dc_get_stats(&t, &st);
        printf("BENCH_TIER cap=%-7u ops=%llu hot=%u hit_rate=%.4f evictions=%llu\n",
               cap, (unsigned long long)ops, H, rate, (unsigned long long)st.evictions);
        dc_destroy(&t);
    }
}

static void run_stream200k(uint32_t cap) {
    dctab_t t;
    dc_init_cap(&t, cap);
    char key[40];
    uint64_t t0 = dc_now_ns();
    for (uint64_t i = 0; i < 200000; ++i) { dcw_k200k(key, sizeof key, i); dc_add(&t, key, (int)i); }
    uint64_t t1 = dc_now_ns();
    double ns = (double)(t1 - t0) / 200000.0;
    dc_stats_t st; dc_get_stats(&t, &st);
    printf("BENCH_STREAM200K cap=%-7u add_ns=%.3f size=%u evictions=%llu\n",
           cap, ns, dc_size(&t), (unsigned long long)st.evictions);
    dc_destroy(&t);
}

int main(int argc, char **argv) {
    uint64_t tier_ops = 100000;
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--tier-ops") && i + 1 < argc) tier_ops = strtoull(argv[++i], NULL, 10);

    init_keys();
    printf("BENCH_BEGIN cc=%s march=x86-64-v3 rounds=%d long_ops=%llu batch=%llux%d\n",
#ifdef __VERSION__
           __VERSION__,
#else
           "unknown",
#endif
           ROUNDS, (unsigned long long)LONG_OPS, (unsigned long long)BATCH_OPS, NBATCH);

    /* 判据口径：默认容量 16 的热微基准 */
    run_mode("lookup", 0, 16);
    run_mode("add_existing", 1, 16);
    run_mode("add_evict_lru", 2, 16);
    /* 256 容量、更接近 L1/L2 工作集的参考数字 */
    run_mode("lookup", 0, 256);
    run_mode("add_existing", 1, 256);
    run_mode("add_evict_lru", 2, 256);

    run_tiers(tier_ops);
    run_stream200k(DC_CAP_MAX);
    run_stream200k(4096);

    printf("BENCH_BUDGET criterion lookup<=25ns add<=20ns (gate on cap=16 batch/long medians)\n");
    printf("BENCH_END\n");
    return 0;
}
