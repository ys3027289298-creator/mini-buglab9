/*
 * consread 标准 4 性能门：一次按版本读 <= 50ns。
 *
 * 计时方法（与同批 pagereclaim 验收同一思路，避免把 clock_gettime 自身
 * 开销算进读路径）：
 *  - 在 100 万版本稠密表上，用固定随机版本序列做批量计时，
 *    每轮 200 万次 cr_get，报告每轮均值的 min/median/max；
 *  - -O2 无 sanitizer 构建下硬门控中位数 <= 50ns；
 *  - ASan/UBSan/TSan 构建只设 2000ns 防退化 tripwire（插桩开销不代表裸读延迟）；
 *  - 另用 rdtsc 抽样单次 cr_get 的周期分布，按 clock_gettime 校准 TSC 频率
 *    换算成 ns，仅作观测，不参与硬门。
 *
 * 由 Makefile 以默认 ASan 构建为 test_consread_perf（宽松门，make run 可过）；
 * tests/run_consread_accept.sh 另以 -O2 构建 build/cr-accept/perf_o2 跑硬门。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "consread.h"
#include "cr_test_util.h"

#define NS_LIMIT_STRICT 50.0
#define NS_LIMIT_SAN    2000.0
#define N_VERSIONS      1000000
#define ITERS           2000000
#define ROUNDS          9
#define LAT_SAMPLES     200001

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t rdtsc_now(void) {
    unsigned lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static uint64_t ts_ns(const struct timespec *ts) {
    return (uint64_t)ts->tv_sec * 1000000000ull + (uint64_t)ts->tv_nsec;
}

int main(void) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    const char *build = "sanitizer";
    const double limit = NS_LIMIT_SAN;
#else
    const char *build = "optimized";
    const double limit = NS_LIMIT_STRICT;
#endif

    crtab_t t;
    cr_init(&t);
    for (int v = 1; v <= N_VERSIONS; v++) {
        if (!cr_put(&t, 1, cr_model_ver((unsigned)v), (unsigned)v)) {
            printf("perf: put failed at v=%d\n", v);
            return 2;
        }
    }

    uint32_t *seq = (uint32_t *)malloc((size_t)ITERS * sizeof(uint32_t));
    if (!seq) { printf("perf: seq alloc failed\n"); return 2; }
    cr_rng_t rng = { 0x517cc1b7u };
    for (int i = 0; i < ITERS; i++)
        seq[i] = cr_rng_next(&rng) % (uint32_t)N_VERSIONS + 1u;

    long sink = 0;
    /* 预热：让页表/缓存与分支预测进入稳态。 */
    for (int i = 0; i < 300000; i++) {
        int val = 0;
        cr_get(&t, 1, seq[i % ITERS], &val);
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
    printf("consread perf [%s]: random 1M-version table, %d reads/round x%d\n",
           build, ITERS, ROUNDS);
    printf("  ns/read batch mean: min=%.2f median=%.2f max=%.2f (limit=%.0f)\n",
           rmin, rmed, rmax, limit);
    free(seq);

    /* rdtsc 单次延迟分布（观测）：用 20ms nanosleep 校准 TSC->ns。 */
    double tsc_ns_per_cycle = 0.0;
    struct timespec sl = { 0, 20 * 1000 * 1000 };
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint64_t c0 = rdtsc_now();
    nanosleep(&sl, NULL);
    uint64_t c1 = rdtsc_now();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint64_t wall = ts_ns(&t1) - ts_ns(&t0);
    if (c1 > c0) tsc_ns_per_cycle = (double)wall / (double)(c1 - c0);

    uint64_t *lat = (uint64_t *)malloc((size_t)LAT_SAMPLES * sizeof(uint64_t));
    if (lat && tsc_ns_per_cycle > 0.0) {
        cr_rng_t lr = { 0x1234abcdu };
        for (int i = 0; i < LAT_SAMPLES; i++) {
            unsigned v = cr_rng_next(&lr) % (uint32_t)N_VERSIONS + 1u;
            int val = 0;
            uint64_t a = rdtsc_now();
            cr_get(&t, 1, v, &val);
            uint64_t b = rdtsc_now();
            lat[i] = (uint64_t)((double)(b - a) * tsc_ns_per_cycle);
            sink += val;
        }
        qsort(lat, LAT_SAMPLES, sizeof(uint64_t), cmp_u64);
        printf("  single-read rdtsc ns: min=%llu p50=%llu p90=%llu p99=%llu max=%llu "
               "(tsc=%.3f ns/cyc)\n",
               (unsigned long long)lat[0],
               (unsigned long long)lat[LAT_SAMPLES / 2],
               (unsigned long long)lat[(size_t)LAT_SAMPLES * 90 / 100],
               (unsigned long long)lat[(size_t)LAT_SAMPLES * 99 / 100],
               (unsigned long long)lat[LAT_SAMPLES - 1], tsc_ns_per_cycle);
        free(lat);
    }

    if (sink == 0) { printf("perf: impossible sink\n"); return 2; }
    int failed = rmed > limit;
    if (failed) {
        printf("consread perf: GATE FAILED median=%.2fns > %.0fns (%s build)\n",
               rmed, limit, build);
        cr_destroy(&t);
        return 1;
    }
    printf("consread perf: gate PASSED (median=%.2fns <= %.0fns, %s build)\n",
           rmed, limit, build);
    cr_destroy(&t);
    return 0;
}
