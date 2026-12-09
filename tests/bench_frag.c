/*
 * bench_frag.c —— 单次统计延迟门限（验收条件 5：统计一次 <= 50ns）。
 *
 * 用 -O2 独立编译：
 *   gcc -O2 -std=c11 -Iinclude tests/bench_frag.c src/frag.c -o build/bench_frag
 *
 * 方法：在 N=1,000,000 的“九成/一成”格局（100,000 个长度 9 的连续段）上，
 * 分批计时 O(1) 统计访问器，用总时间 / 调用数得到单次延迟，
 * 并报告每批的中位数与最小值。时钟开销按批摊销。
 * 退出码：中位单次延迟 > 50ns 时为 1。
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

#include "frag.h"
#include "trim.h"

static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1.0e9 + (double)ts.tv_nsec;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* 对 fn 做 BATCH 次调用，返回平均每次纳秒；sink 防止优化掉调用。 */
typedef uint64_t (*stat_fn)(const frag_grid_t *);

static double bench_scalar(const frag_grid_t *g, stat_fn fn, int calls, uint64_t *sink)
{
    uint64_t acc = 0;
    double t0 = now_ns();
    for (int i = 0; i < calls; i++)
        acc += fn(g);
    double t1 = now_ns();
    *sink ^= acc;
    return (t1 - t0) / (double)calls;
}

/* 结构体快照版本（frag_stats 返回 64 字节）。 */
static double bench_stats(const frag_grid_t *g, int calls, uint64_t *sink)
{
    uint64_t acc = 0;
    double t0 = now_ns();
    for (int i = 0; i < calls; i++) {
        frag_stat_t s = frag_stats(g);
        acc += s.segments + s.free_blocks + (uint64_t)s.largest_run;
    }
    double t1 = now_ns();
    *sink ^= acc;
    return (t1 - t0) / (double)calls;
}

int main(void)
{
    const size_t N = 1000000;
    frag_grid_t *g = frag_new(N);
    if (!g) { printf("bench: frag_new failed\n"); return 2; }
    frag_reset(g, 0);
    for (size_t k = 0; k < 100000; k++)
        frag_reclaim(g, k * 10, 9);

    printf("bench: N=%zu free=%zu segments=%zu (correct frag=%.4f)\n",
           N, frag_free_blocks(g), frag_segment_count(g),
           frag_fragmentation_rate(g));

    const int BATCH = 20000;
    const int ROUNDS = 31;
    double per_call[ROUNDS];
    uint64_t sink = 0;

    /* 预热（含页错误 / 分支预测 / 缓存）。 */
    for (int i = 0; i < 200000; i++)
        sink += frag_segment_count(g);
    bench_stats(g, 100000, &sink);

    double best_stats = 1e18, sum_stats = 0;
    for (int r = 0; r < ROUNDS; r++) {
        per_call[r] = bench_stats(g, BATCH, &sink);
        if (per_call[r] < best_stats) best_stats = per_call[r];
        sum_stats += per_call[r];
    }
    double sorted[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) sorted[r] = per_call[r];
    qsort(sorted, ROUNDS, sizeof(double), cmp_double);
    double median_stats = sorted[ROUNDS / 2];
    double mean_stats = sum_stats / ROUNDS;

    double ns_seg = bench_scalar(g, frag_segment_count, 200000, &sink);
    double ns_free = bench_scalar(g, frag_free_blocks, 200000, &sink);
    double ns_rate = 0.0;
    {
        uint64_t acc = 0;
        double t0 = now_ns();
        for (int i = 0; i < 200000; i++) {
            volatile double r = frag_fragmentation_rate(g);
            acc += (uint64_t)(r * 1e9);
        }
        double t1 = now_ns();
        ns_rate = (t1 - t0) / 200000.0;
        sink ^= acc;
    }

    /* 对照：旧口径 trim_run 在 TR=32 上的扫描成本（修复后它也是 run 计数）。 */
    trim_t t;
    trim_init(&t);
    for (int i = 0; i < TR; i++) t.used[i] = 1;
    trim_mark(&t, 4, 8);
    double t0 = now_ns();
    int z = 0;
    for (int i = 0; i < 200000; i++) z += trim_run(&t);
    double t1 = now_ns();
    double ns_trim = (t1 - t0) / 200000.0;
    sink ^= (uint64_t)z;

    /* 对照：N=1M 全量暴力扫描一次的成本（说明为什么统计必须走增量缓存）。 */
    t0 = now_ns();
    size_t os = frag_scan_segments(g);
    t1 = now_ns();
    double us_scan = (t1 - t0) / 1000.0;

    printf("----------------------------------------------------------------------\n");
    printf("frag_stats snapshot  : best=%6.2f ns  median=%6.2f ns  mean=%6.2f ns/call\n",
           best_stats, median_stats, mean_stats);
    printf("frag_segment_count  : %6.2f ns/call\n", ns_seg);
    printf("frag_free_blocks    : %6.2f ns/call\n", ns_free);
    printf("frag_fragmentation  : %6.2f ns/call (incl. double divide)\n", ns_rate);
    printf("trim_run(TR=32 scan): %6.2f ns/call\n", ns_trim);
    printf("frag_scan_segments(N=1M, O(N)): %8.2f us once (segments=%zu)\n", us_scan, os);
    printf("sink=%llu\n", (unsigned long long)sink);
    printf("----------------------------------------------------------------------\n");

    int ok = median_stats <= 50.0;
    printf("GATE  stats median <= 50 ns : %s (%.2f ns)\n", ok ? "PASS" : "FAIL", median_stats);
    frag_destroy(g);
    return ok ? 0 : 1;
}
