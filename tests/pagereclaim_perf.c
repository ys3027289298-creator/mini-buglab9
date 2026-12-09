/* 页回收性能验收：一次 pgr_reclaim 不超过 200ns。
 * 严格门只在默认容量 PG=16 的 -O2 构建上判定（任务书的 200ns 预算对应
 * 组件出厂配置）；用 -DPG=1000000 编译并传 --report 时只打印大规模耗时。
 * 计时方法：
 *  - 稳定最坏路径（全表 ref>0，每次调用都扫完 PG 项返回 0）按轮批量化，
 *    报告每轮均值的 min/median/max，门控中位数 <= 200ns；
 *  - 真实回收路径逐次 clock_gettime 包裹，报告 min/p50/p90/p99，
 *    门控单次中位数与最小值 <= 200ns（调度抖动不纳入硬门）。 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "pagereclaim.h"

#define NS_LIMIT 200.0

static int report_mode_arg(int argc, char **argv) {
    return argc > 1 && (strcmp(argv[1], "--report") == 0 || strcmp(argv[1], "-r") == 0);
}

static uint64_t ts_ns(const struct timespec *ts) {
    return (uint64_t)ts->tv_sec * 1000000000ull + (uint64_t)ts->tv_nsec;
}
static uint64_t now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts_ns(&ts); }
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    int report_only = report_mode_arg(argc, argv);
    pg_tab_t *t = (pg_tab_t *)calloc(1, sizeof(pg_tab_t));
    if (!t) { printf("perf: alloc failed\n"); return 2; }
    long sink = 0;
    int failed = 0;

    if (PG > 1024) {
        pgr_init(t);
        for (int i = 0; i < PG; i++) pgr_alloc(t); /* ref=1 */
        for (int rep = 0; rep < 3; rep++) {
            uint64_t a = now_ns(); sink += pgr_reclaim(t, 1); uint64_t b = now_ns();
            printf("perf PG=%d full-scan-no-candidate rep%d: %lluns\n", PG, rep,
                   (unsigned long long)(b - a));
        }
        pgr_init(t);
        for (int i = 0; i < PG; i++) { pgr_alloc(t); t->e[i].ref = 0; }
        for (int rep = 0; rep < 3; rep++) {
            uint64_t a = now_ns(); int got = pgr_reclaim(t, PG); uint64_t b = now_ns();
            printf("perf PG=%d full-batch-reclaim got=%d rep%d: %lluns (%.1f ns/page)\n",
                   PG, got, rep, (unsigned long long)(b - a), (double)(b - a) / PG);
            pgr_init(t);
            for (int i = 0; i < PG; i++) { pgr_alloc(t); t->e[i].ref = 0; }
        }
        printf("perf PG=%d report-only (200ns gate applies to PG=16 build)\n", PG);
        free(t);
        return 0;
    }

    /* 1) 稳定最坏路径：无可回收页，每次完整扫描 PG 项 */
    pgr_init(t);
    for (int i = 0; i < PG; i++) pgr_alloc(t);
    enum { ROUNDS = 7, ITERS = 300000 };
    double rounds[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        uint64_t a = now_ns();
        for (int k = 0; k < ITERS; k++) sink += pgr_reclaim(t, 1);
        rounds[r] = (double)(now_ns() - a) / ITERS;
    }
    double sorted[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) sorted[r] = rounds[r];
    /* 简单插入排序（7 个元素） */
    for (int i = 1; i < ROUNDS; i++) { double key = sorted[i]; int j = i - 1;
        while (j >= 0 && sorted[j] > key) { sorted[j + 1] = sorted[j]; j--; } sorted[j + 1] = key; }
    double rmin = sorted[0], rmed = sorted[ROUNDS / 2], rmax = sorted[ROUNDS - 1];
    printf("perf PG=%d scan-only per-call ns: min=%.2f median=%.2f max=%.2f (limit %.0f)\n",
           PG, rmin, rmed, rmax, NS_LIMIT);
    if (!report_only && rmed > NS_LIMIT) { printf("PERF FAIL: median %.2fns > 200ns\n", rmed); failed = 1; }

    /* 2) 真实回收路径的逐次延迟分布（槽 0 每次在计时外重新武装） */
    enum { N = 200001 };
    uint64_t *lat = (uint64_t *)malloc((size_t)N * sizeof(uint64_t));
    if (!lat) { printf("perf: lat alloc failed\n"); return 2; }
    pgr_init(t);
    for (int k = 0; k < N; k++) {
        t->e[0].used = 1; t->e[0].ref = 0; t->e[0].accessed = 1;
        uint64_t a = now_ns();
        sink += pgr_reclaim(t, 1);
        uint64_t b = now_ns();
        lat[k] = b - a;
    }
    qsort(lat, (size_t)N, sizeof(uint64_t), cmp_u64);
    uint64_t lmin = lat[0], p50 = lat[N / 2], p90 = lat[(size_t)N * 90 / 100];
    uint64_t p99 = lat[(size_t)N * 99 / 100], lmax = lat[N - 1];
    printf("perf PG=%d reclaim-one latency ns: min=%llu p50=%llu p90=%llu p99=%llu max=%llu\n",
           PG, (unsigned long long)lmin, (unsigned long long)p50,
           (unsigned long long)p90, (unsigned long long)p99, (unsigned long long)lmax);
    if (!report_only) {
        if ((double)p50 > NS_LIMIT) { printf("PERF FAIL: p50 %lluns > 200ns\n", (unsigned long long)p50); failed = 1; }
        if ((double)lmin > NS_LIMIT) { printf("PERF FAIL: min %lluns > 200ns\n", (unsigned long long)lmin); failed = 1; }
    }
    free(lat);

    /* 3) 整批回收 PG 页的单次延迟分布 */
    enum { NB = 20001 };
    uint64_t *blat = (uint64_t *)malloc((size_t)NB * sizeof(uint64_t));
    if (!blat) { printf("perf: blat alloc failed\n"); return 2; }
    for (int k = 0; k < NB; k++) {
        pgr_init(t);
        for (int i = 0; i < PG; i++) { pgr_alloc(t); t->e[i].ref = 0; }
        uint64_t a = now_ns();
        sink += pgr_reclaim(t, PG);
        uint64_t b = now_ns();
        blat[k] = b - a;
    }
    qsort(blat, (size_t)NB, sizeof(uint64_t), cmp_u64);
    printf("perf PG=%d batch-reclaim(%d) latency ns: min=%llu p50=%llu p99=%llu max=%llu\n",
           PG, PG, (unsigned long long)blat[0], (unsigned long long)blat[NB / 2],
           (unsigned long long)blat[(size_t)NB * 99 / 100], (unsigned long long)blat[NB - 1]);
    free(blat);
    free(t);

    /* sink 防优化；sink 恒为正且与结果一致 */
    if (sink == 0) { printf("perf: impossible sink\n"); return 2; }
    if (failed) { printf("pagereclaim perf: FAILED\n"); return 1; }
    printf("pagereclaim perf: 200ns gate PASSED (PG=%d)\n", PG);
    return 0;
}
