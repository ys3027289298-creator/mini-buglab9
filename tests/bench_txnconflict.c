/*
 * bench_txnconflict.c —— 单次冲突判定延迟基准（-O2 构建，make bench）。
 *
 * 用 rdtsc 对每次 te_judge 单独计时，TSC 频率用 CLOCK_MONOTONIC 标定，
 * 固定到 CPU0 减少调度迁移噪声；输出 min/p50/p95/p99/p999/max（ns）
 * 与 <=100ns 样本占比。门限：冲突判定 p99 <= 100ns，否则退出码 1。
 * 另给一批量吞吐的摊薄 ns/call 作交叉参考。
 */
#define _GNU_SOURCE
#include "txnengine.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __linux__
#include <sched.h>
#endif

#define GATE_NS 100.0
#define SAMPLES 200000u
#define WARMUP  20000u

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline uint64_t rdtsc(void) {
    unsigned lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void pin_cpu0(void) {
#ifdef __linux__
    cpu_set_t cs;
    CPU_ZERO(&cs);
    CPU_SET(0, &cs);
    if (sched_setaffinity(0, sizeof(cs), &cs) != 0)
        printf("  (提示: sched_setaffinity 失败，计时可能含调度噪声)\n");
#endif
}

static uint64_t calibrate_tsc_hz(void) {
    uint64_t t0 = mono_ns();
    uint64_t c0 = rdtsc();
    struct timespec sl = { 0, 50 * 1000 * 1000 };
    nanosleep(&sl, NULL);
    uint64_t c1 = rdtsc();
    uint64_t t1 = mono_ns();
    uint64_t dt = t1 - t0;
    if (dt == 0) return 0;
    return (c1 - c0) * 1000000000ull / dt;
}

/* 测量单一判定场景；cycles 数组排序后统计。返回 p99(ns)。 */
static double measure(const char *name, txnengine_t *e,
                      uint32_t txn, uint32_t key_base, uint32_t key_span,
                      uint64_t tsc_hz) {
    volatile uint64_t sink = 0;
    for (uint32_t i = 0; i < WARMUP; i++) {
        uint32_t peer = 0;
        uint32_t k = key_base + (key_span ? (i % key_span) : 0u);
        sink += (uint64_t)te_judge(e, txn, k, &peer) + peer;
    }

    uint64_t *cyc = (uint64_t *)malloc((size_t)SAMPLES * sizeof(uint64_t));
    if (!cyc) { printf("OOM\n"); exit(2); }
    for (uint32_t i = 0; i < SAMPLES; i++) {
        uint32_t peer = 0;
        uint32_t k = key_base + (key_span ? (i % key_span) : 0u);
        uint64_t c0 = rdtsc();
        int v = te_judge(e, txn, k, &peer);
        uint64_t c1 = rdtsc();
        cyc[i] = c1 - c0;
        sink += (uint64_t)v + peer;
    }
    qsort(cyc, SAMPLES, sizeof(uint64_t), cmp_u64);

    double to_ns = tsc_hz ? (1e9 / (double)tsc_hz) : 1.0;
    double ns_min = (double)cyc[0] * to_ns;
    double ns_p50 = (double)cyc[SAMPLES / 2] * to_ns;
    double ns_p95 = (double)cyc[(size_t)SAMPLES * 95 / 100] * to_ns;
    double ns_p99 = (double)cyc[(size_t)SAMPLES * 99 / 100] * to_ns;
    double ns_p999 = (double)cyc[(size_t)SAMPLES * 999 / 1000] * to_ns;
    double ns_max = (double)cyc[SAMPLES - 1] * to_ns;
    uint64_t under = 0;
    for (uint32_t i = 0; i < SAMPLES; i++)
        if ((double)cyc[i] * to_ns <= GATE_NS) under++;

    printf("  %-22s min=%6.2f p50=%6.2f p95=%6.2f p99=%6.2f "
           "p999=%7.2f max=%9.2f ns | <=100ns: %.3f%%\n",
           name, ns_min, ns_p50, ns_p95, ns_p99, ns_p999, ns_max,
           100.0 * (double)under / (double)SAMPLES);
    printf("    (checksum sink=%llu, tsc=%llu Hz)\n",
           (unsigned long long)sink, (unsigned long long)tsc_hz);

    free(cyc);
    return ns_p99;
}

/* 批量摊薄吞吐：N 次判定总墙钟 / N。 */
static double batch_amortized_ns(txnengine_t *e, uint32_t txn,
                                uint32_t key_base, uint32_t key_span,
                                uint64_t iters) {
    volatile uint64_t sink = 0;
    uint64_t t0 = mono_ns();
    for (uint64_t i = 0; i < iters; i++) {
        uint32_t peer = 0;
        uint32_t k = key_base + (uint32_t)(i % key_span);
        sink += (uint64_t)te_judge(e, txn, k, &peer) + peer;
    }
    uint64_t dt = mono_ns() - t0;
    (void)sink;
    return (double)dt / (double)iters;
}

int main(void) {
    pin_cpu0();
    uint64_t tsc_hz = calibrate_tsc_hz();
    printf("== bench_txnconflict: 单次冲突判定延迟门限 %.0f ns "
           "(samples=%u, tsc_hz=%llu) ==\n",
           GATE_NS, SAMPLES, (unsigned long long)tsc_hz);

    txnengine_t *e = te_new();
    if (!e) { printf("te_new failed\n"); return 2; }

    /* 真实规模格局：20000 个键各由事务1 写过（键 id 1..20000）。 */
    const uint32_t K = 20000u;
    for (uint32_t k = 1; k <= K; k++) {
        uint32_t peer = 0;
        int v = te_write(e, 1, k, &peer, &v);
        if (v != TE_VERDICT_CLEAN) {
            printf("setup write %u unexpected v=%d rc=%d\n", k, v, v);
            return 2;
        }
    }

    double p99_conflict = measure("judge CONFLICT", e, 2, 1, K, tsc_hz);
    double p99_self = measure("judge SELF(repeat)", e, 1, 1, K, tsc_hz);
    double p99_clean = measure("judge CLEAN(miss)", e, 2, 100000u, 1u, tsc_hz);

    double batch_conflict = batch_amortized_ns(e, 2, 1, K, 20000000u);
    printf("  批量摊薄(20M 次 CONFLICT 判定): %.2f ns/call\n", batch_conflict);

    te_free(e);

    int ok = p99_conflict <= GATE_NS;
    printf("\nGATE: 冲突判定 p99 = %.2f ns %s %.0f ns -> %s\n",
           p99_conflict, ok ? "<=" : ">", GATE_NS, ok ? "PASS" : "FAIL");
    /* SELF/CLEAN 同属一次哈希查找量级，一并报告但门限只卡冲突判定。 */
    if (p99_self > GATE_NS || p99_clean > GATE_NS)
        printf("NOTE: 其他判定路径 p99 超过门限（self=%.2f clean=%.2f）\n",
               p99_self, p99_clean);
    return ok ? 0 : 1;
}
