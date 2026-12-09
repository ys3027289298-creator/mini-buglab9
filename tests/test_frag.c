/*
 * test_frag.c —— 碎片段统计修复的验收测试。
 *
 * 覆盖任务规定的全部硬性条件：
 *   1. 连续的块算一段；
 *   2. 分散的块按段数算；
 *   3. 段数不超过块的个数；
 *   4. 回收之后的空闲总量等于标记（实际翻转）的量；
 *   5. 单次统计 <= 50ns（严格门限由 tests/bench_frag.c 在 -O2 下执行，
 *      本文件在 ASan/-O0 构建中只做宽松的回归门限并打印实测值）；
 *   6. 一万次回收之后段数与暴力扫描的实际值逐项相符；
 *   7. 块数 32 -> 1,000,000 每一落差都满足前四条；
 *   8. 连续空闲长度 1 -> 整块每一档都恰好算一段（N=32 全枚举）。
 * 另外回归原始 trim 组件的题面场景（8 连块被误报 8 段）。
 *
 * 退出码：全部通过 0，任一失败 1。
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#include "frag.h"
#include "trim.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("  FAIL[%s:%d]: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1.0e9 + (double)ts.tv_nsec;
}

/* 确定性 RNG（xorshift64），保证压测可复现。 */
static uint64_t rng_state = 0x123456789abcdef0ULL;
static uint64_t rng_next(void)
{
    uint64_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng_state = x;
    return x;
}

/* 增量缓存计数器与 O(N) 暴力扫描（库内参考实现，独立于增量窗口逻辑）逐项对齐。 */
static void assert_matches_oracle(frag_grid_t *g, const char *tag)
{
    frag_stat_t s = frag_stats(g);
    size_t of = frag_scan_free(g);
    size_t os = frag_scan_segments(g);
    size_t ol = frag_scan_largest(g);

    CHECK(s.free_blocks == of, "%s: free cached=%zu scan=%zu", tag, s.free_blocks, of);
    CHECK(s.segments == os, "%s: segments cached=%zu scan=%zu", tag, s.segments, os);
    CHECK(s.largest_run == ol, "%s: largest cached=%zu scan=%zu", tag, s.largest_run, ol);
    /* 条件 3：段数不超过块数；且每段至少 1 块，段数也不超过空闲块数。 */
    CHECK(s.segments <= s.blocks, "%s: segments=%zu > blocks=%zu", tag, s.segments, s.blocks);
    CHECK(s.segments <= s.free_blocks, "%s: segments=%zu > free=%zu", tag, s.segments, s.free_blocks);
    CHECK(s.free_blocks <= s.blocks, "%s: free=%zu > blocks=%zu", tag, s.free_blocks, s.blocks);
    CHECK(s.used_blocks + s.free_blocks == s.blocks, "%s: used+free != blocks", tag);
    /* 枚举结果与扫描段数一致，且每段长度之和等于空闲块数。 */
    size_t cap = s.segments ? s.segments + 1 : 1;
    frag_run_t *runs = (frag_run_t *)malloc(cap * sizeof(*runs));
    size_t total = frag_runs(g, runs, cap);
    CHECK(total == os, "%s: frag_runs total=%zu scan=%zu", tag, total, os);
    size_t sum_len = 0;
    for (size_t i = 0; i < total && i < cap; i++) {
        CHECK(runs[i].len >= 1, "%s: run %zu empty", tag, i);
        CHECK(runs[i].start + runs[i].len <= frag_blocks(g), "%s: run %zu past end", tag, i);
        if (i > 0) {
            /* 不同段之间至少隔 1 个占用块：后段起点必须严格晚于前段末尾。 */
            size_t prev_end = runs[i - 1].start + runs[i - 1].len;
            CHECK(runs[i].start > prev_end,
                  "%s: runs overlap/unsorted at %zu (prev_end=%zu start=%zu)",
                  tag, i, prev_end, runs[i].start);
        }
        sum_len += runs[i].len;
    }
    CHECK(sum_len == s.free_blocks, "%s: run len sum=%zu free=%zu", tag, sum_len, s.free_blocks);
    free(runs);
}

/* ============ 1. 原始 trim 组件回归（题面八连块场景） ============ */
static void test_legacy_trim(void)
{
    printf("[1] legacy trim component\n");

    /* 题面原样：32 块全部占用，回收 4..11 共 8 个连续块。 */
    trim_t t;
    trim_init(&t);
    for (int i = 0; i < TR; i++) t.used[i] = 1;
    int ok = trim_mark(&t, 4, 8);
    int segs = trim_run(&t);
    int freec = trim_free_count(&t);
    printf("    canonical: mark(4,8) mark_ok=%d freed=%d free=%d segments=%d (expect segments=1)\n",
           ok, t.freed, freec, segs);
    CHECK(ok == 1, "trim_mark rejected valid range");
    CHECK(t.freed == 8, "legacy freed marked amount=%d expect 8", t.freed);
    CHECK(freec == 8, "trim_free_count=%d expect 8", freec);
    CHECK(segs == 1, "8 contiguous blocks reported %d segments, expect 1", segs);

    /* 分散的 8 个单块：下标 0,4,...,28，互不相邻 -> 8 段（旧行为在这种情形下数值恰好对）。 */
    trim_t d;
    trim_init(&d);
    for (int i = 0; i < TR; i++) d.used[i] = 1;
    for (int k = 0; k < 8; k++)
        CHECK(trim_mark(&d, k * 4, 1) == 1, "scattered mark failed at %d", k * 4);
    CHECK(trim_free_count(&d) == 8, "scattered free=%d expect 8", trim_free_count(&d));
    CHECK(trim_run(&d) == 8, "8 scattered blocks reported %d segments expect 8", trim_run(&d));

    /* 条件 8（TR=32 全长度枚举）：连续空闲长度 1..32，每一档都恰好一段，
     * 分别在起点对齐和居中两种位置验证。 */
    for (int len = 1; len <= TR; len++) {
        int offsets[2] = {0, (TR - len) / 2};
        for (int oi = 0; oi < 2; oi++) {
            int off = offsets[oi];
            trim_t e;
            trim_init(&e);
            for (int i = 0; i < TR; i++) e.used[i] = 1;
            CHECK(trim_mark(&e, off, len) == 1, "exhaustive mark off=%d len=%d", off, len);
            CHECK(trim_run(&e) == 1, "contiguous len=%d off=%d -> segments=%d expect 1",
                  len, off, trim_run(&e));
            CHECK(trim_free_count(&e) == len, "contiguous len=%d off=%d free=%d",
                  len, off, trim_free_count(&e));
        }
    }

    /* 随机模式下 trim_run 必须等于暴力段数。 */
    for (int rep = 0; rep < 2000; rep++) {
        trim_t e;
        trim_init(&e);
        for (int i = 0; i < TR; i++) e.used[i] = (rng_next() & 1);
        int expect = 0, prev = 0;
        for (int i = 0; i < TR; i++) {
            int cur = !e.used[i];
            if (cur && !prev) expect++;
            prev = cur;
        }
        CHECK(trim_run(&e) == expect, "random trim rep=%d got=%d expect=%d", rep, trim_run(&e), expect);
        CHECK(trim_run(&e) <= TR, "trim segments exceed TR");
    }
    printf("    exhaustive lengths 1..%d at 2 offsets + 2000 random patterns: OK\n", TR);
}

/* ============ 2. 条件 6：一万次回收，逐步对齐实际段数 ============ */
static void test_10k_reclaims(size_t n)
{
    printf("[2] 10000 reclaims on N=%zu with per-step oracle\n", n);
    frag_grid_t *g = frag_new(n);
    CHECK(g != NULL, "frag_new(%zu) returned NULL", n);
    frag_reset(g, 0); /* 全部占用起步 */

    for (int step = 1; step <= 10000; step++) {
        size_t from = (size_t)(rng_next() % n);
        size_t maxlen = n - from;
        size_t len = 1 + (size_t)(rng_next() % (maxlen < 128 ? maxlen : 128));
        size_t free_before = frag_free_blocks(g);
        size_t ret = frag_reclaim(g, from, len);
        CHECK(ret != (size_t)-1, "step %d reclaim rejected [%zu,%zu)", step, from, from + len);
        size_t free_after = frag_free_blocks(g);
        /* 条件 4：空闲增量必须等于本次真正标记翻转的量，且与返回值一致。 */
        CHECK(free_after - free_before == ret,
              "step %d free delta=%zu ret=%zu", step, free_after - free_before, ret);
        /* 每一步都与暴力扫描相符（N=4096 时全扫描成本可接受）。 */
        char tag[64];
        snprintf(tag, sizeof tag, "10k step %d", step);
        assert_matches_oracle(g, tag);
        if (g_failures > 0 && g_checks > 0) {
            /* 失败已记录；继续跑没有意义但也不要刷屏，直接结束本组。 */
            frag_destroy(g);
            return;
        }
    }
    frag_stat_t s = frag_stats(g);
    printf("    after 10000 reclaims: free=%zu segments=%zu largest=%zu calls=%llu\n",
           s.free_blocks, s.segments, s.largest_run, (unsigned long long)s.reclaim_calls);
    CHECK(s.reclaim_calls == 10000, "reclaim_calls=%llu expect 10000",
          (unsigned long long)s.reclaim_calls);
    frag_destroy(g);
}

/* ============ 3. 条件 7/8：块数 32 -> 1,000,000 每一档 ============ */
static const size_t SIZES[] = {
    32, 48, 64, 96, 128, 256, 512, 1024, 2048, 4096,
    8192, 16384, 32768, 65536, 131072, 262144, 524288, 1000000
};

static void test_size_sweep(void)
{
    printf("[3] size sweep %zu tiers (32 .. 1,000,000)\n", sizeof SIZES / sizeof SIZES[0]);
    for (size_t si = 0; si < sizeof SIZES / sizeof SIZES[0]; si++) {
        size_t n = SIZES[si];
        char tag[64];
        snprintf(tag, sizeof tag, "N=%zu", n);
        frag_grid_t *g = frag_new(n);
        CHECK(g != NULL, "%s alloc failed", tag);

        /* 全占用 -> 0 段 0 空闲。 */
        frag_reset(g, 0);
        assert_matches_oracle(g, tag);
        CHECK(frag_segment_count(g) == 0 && frag_free_blocks(g) == 0, "%s all-used init", tag);

        /* 全空闲 -> 恰好一整段（条件 8 的“整块”档）。 */
        frag_reset(g, 1);
        assert_matches_oracle(g, tag);
        CHECK(frag_segment_count(g) == 1, "%s all-free segments=%zu expect 1",
              tag, frag_segment_count(g));
        CHECK(frag_largest_run(g) == n, "%s all-free largest", tag);

        /* 条件 1 + 8：单个连续空闲段，长度取 {1, 一半, N-1, N}，
         * 位置取起点 / 居中 / 末尾；N==32 时长度 1..32 全枚举。 */
        size_t lens[4] = {1, n / 2 > 0 ? n / 2 : 1, n - 1, n};
        for (size_t li = 0; li < 4; li++) {
            size_t L = lens[li];
            if (L == 0 || L > n) continue;
            size_t offs[3] = {0, (n - L) / 2, n - L};
            for (size_t oi = 0; oi < 3; oi++) {
                size_t off = offs[oi];
                frag_reset(g, 0);
                size_t ret = frag_reclaim(g, off, L);
                CHECK(ret == L, "%s contiguous L=%zu off=%zu ret=%zu expect %zu",
                      tag, L, off, ret, L);
                CHECK(frag_segment_count(g) == 1,
                      "%s contiguous L=%zu off=%zu segments=%zu expect 1",
                      tag, L, off, frag_segment_count(g));
                CHECK(frag_free_blocks(g) == L, "%s contiguous L=%zu free=%zu",
                      tag, L, frag_free_blocks(g));
                CHECK(frag_largest_run(g) == L, "%s contiguous L=%zu largest=%zu",
                      tag, L, frag_largest_run(g));
                frag_run_t run;
                CHECK(frag_runs(g, &run, 1) == 1, "%s run enum count", tag);
                CHECK(run.start == off && run.len == L,
                      "%s run=[%zu,%zu) expect [%zu,%zu)", tag, run.start, run.len, off, L);
                assert_matches_oracle(g, tag);
            }
        }
        if (n == 32) {
            for (size_t L = 1; L <= n; L++) {
                frag_reset(g, 0);
                CHECK(frag_reclaim(g, 0, L) == L, "exhaustive frag L=%zu", L);
                CHECK(frag_segment_count(g) == 1, "frag exhaustive L=%zu seg=%zu",
                      L, frag_segment_count(g));
            }
        }

        /* 条件 2：最大分散模式——隔块回收（偶数下标），每块自成一段，
         * 段数 == 空闲块数 == ceil(N/2)。 */
        frag_reset(g, 0);
        size_t expect_scattered = (n + 1) / 2;
        for (size_t i = 0; i < n; i += 2)
            CHECK(frag_reclaim(g, i, 1) == 1, "%s scattered reclaim at %zu", tag, i);
        CHECK(frag_free_blocks(g) == expect_scattered, "%s scattered free", tag);
        CHECK(frag_segment_count(g) == expect_scattered,
              "%s scattered segments=%zu expect %zu", tag, frag_segment_count(g), expect_scattered);
        assert_matches_oracle(g, tag);

        /* 成组分散：每 8 块回收连续 4 块（段长 4，间隔 4 占用），段数=回收区间数。 */
        frag_reset(g, 0);
        size_t groups = 0;
        for (size_t s = 0; s + 4 <= n; s += 8) {
            CHECK(frag_reclaim(g, s, 4) == 4, "%s group reclaim at %zu", tag, s);
            groups++;
        }
        CHECK(frag_segment_count(g) == groups,
              "%s grouped segments=%zu expect %zu", tag, frag_segment_count(g), groups);
        assert_matches_oracle(g, tag);

        /* 随机回收序列（含重叠/越界防护外的任意区间），终点与中途对齐预言机。 */
        frag_reset(g, 0);
        int ops = (n >= 262144) ? 128 : 600;
        for (int op = 0; op < ops; op++) {
            size_t from = (size_t)(rng_next() % n);
            size_t maxlen = n - from;
            size_t span = maxlen < 256 ? maxlen : 256;
            size_t len = 1 + (size_t)(rng_next() % span);
            size_t before = frag_free_blocks(g);
            size_t ret = frag_reclaim(g, from, len);
            CHECK(ret != (size_t)-1, "%s random op %d rejected", tag, op);
            CHECK(frag_free_blocks(g) - before == ret, "%s random op %d delta", tag, op);
            if (n <= 65536 || op % 64 == 0 || op == ops - 1)
                assert_matches_oracle(g, tag);
        }
        assert_matches_oracle(g, tag);
        printf("    %-8s OK  (final free=%zu seg=%zu)\n", tag,
               frag_free_blocks(g), frag_segment_count(g));
        frag_destroy(g);
    }
}

/* ============ 4. 题面叙事的精确复现：八连块 vs 九成/一成压测格局 ============ */
static void test_story_numbers(void)
{
    printf("[4] story numbers: 8 contiguous vs 90%%/10%% stress pattern\n");

    /* 微观题面：N=32，8 连块。错误口径（按块计段）= 8 -> 碎片率 8/32=25%（该小例）；
     * 正确口径 = 1 段。上层若用“段数/块数”，错误实现把段数报成空闲块数。 */
    frag_grid_t *g32 = frag_new(32);
    frag_reset(g32, 0);
    frag_reclaim(g32, 4, 8);
    frag_stat_t s32 = frag_stats(g32);
    CHECK(s32.segments == 1, "story 8-contig segments=%zu expect 1", s32.segments);
    CHECK(s32.free_blocks == 8, "story 8-contig free=%zu expect 8", s32.free_blocks);
    CHECK(fabs(frag_fragmentation_rate(g32) - 1.0 / 32.0) < 1e-15,
          "story rate=%f", frag_fragmentation_rate(g32));
    CHECK(fabs(frag_run_density(g32) - 1.0 / 8.0) < 1e-15,
          "story run-density=%f expect 0.125", frag_run_density(g32));
    /* 错误实现的报法：每块一段 => 8 段，run-density=1.0。 */
    CHECK((double)s32.free_blocks / (double)s32.free_blocks == 1.0, "buggy density sanity");
    frag_destroy(g32);

    /* 宏观压测格局：N=1,000,000，重复 100,000 个“9 空闲 + 1 占用”单元，
     * 空闲 900,000 块，恰好 100,000 个长度 9 的连续段。
     *   错误（逐块计段）：段数报 900,000 -> 碎片率 900000/1000000 = 0.90（九成误判）；
     *   正确（合并 run）：段数 100,000 -> 碎片率 100000/1000000 = 0.10（实际一成）。 */
    size_t N = 1000000;
    frag_grid_t *g = frag_new(N);
    frag_reset(g, 0);
    for (size_t k = 0; k < 100000; k++) {
        size_t start = k * 10;
        size_t ret = frag_reclaim(g, start, 9);
        CHECK(ret == 9, "story pattern reclaim k=%zu ret=%zu", k, ret);
    }
    frag_stat_t s = frag_stats(g);
    size_t oracle_seg = frag_scan_segments(g);
    CHECK(s.free_blocks == 900000, "story free=%zu expect 900000", s.free_blocks);
    CHECK(s.segments == 100000, "story segments=%zu expect 100000", s.segments);
    CHECK(oracle_seg == 100000, "story oracle segments=%zu", oracle_seg);
    CHECK(s.largest_run == 9, "story largest=%zu expect 9", s.largest_run);
    double correct_rate = frag_fragmentation_rate(g);
    double buggy_rate = (double)s.free_blocks / (double)N; /* 旧实现 trim_run 口径 */
    printf("    N=1e6 pattern: buggy rate=%.4f (expect 0.90)  correct rate=%.4f (expect 0.10)\n",
           buggy_rate, correct_rate);
    CHECK(fabs(buggy_rate - 0.90) < 1e-12, "buggy rate=%f", buggy_rate);
    CHECK(fabs(correct_rate - 0.10) < 1e-12, "correct rate=%f", correct_rate);
    assert_matches_oracle(g, "story-1m");

    /* 统计热路径延迟（宽松门限；严格 50ns 门限在 bench_frag -O2）。 */
    const int BATCH = 200000;
    uint64_t sink = 0;
    double t0 = now_ns();
    for (int i = 0; i < BATCH; i++) {
        frag_stat_t st = frag_stats(g);
        sink += st.segments + st.free_blocks;
    }
    double t1 = now_ns();
    double ns_per_call = (t1 - t0) / (double)BATCH;
    printf("    frag_stats latency under this build: %.2f ns/call (sink=%llu)\n",
           ns_per_call, (unsigned long long)sink);
    CHECK(ns_per_call < 500.0, "frag_stats too slow under test build: %.1f ns", ns_per_call);
    frag_destroy(g);
}

/* ============ 5. 写入路径原语：连续分配 / 切分 / 再回收 ============ */
static void test_alloc_path(void)
{
    printf("[5] write-path alloc/reclaim lifecycle\n");
    frag_grid_t *g = frag_new(64);
    frag_reset(g, 1); /* 新卷全空闲：1 个大段 */
    CHECK(frag_segment_count(g) == 1, "fresh volume segments");

    size_t a = frag_alloc_contig(g, 8);
    CHECK(a == 0, "first alloc start=%zu expect 0", a);
    CHECK(frag_free_blocks(g) == 56, "after alloc free=%zu", frag_free_blocks(g));
    /* 段首分配 8 块后，剩余 [8,64) 仍是一整段。 */
    CHECK(frag_segment_count(g) == 1, "after head alloc segments=%zu expect 1",
          frag_segment_count(g));

    size_t b = frag_alloc_contig(g, 56);
    CHECK(b == 8, "second alloc start=%zu expect 8", b);
    CHECK(frag_free_blocks(g) == 0 && frag_segment_count(g) == 0, "all used");
    CHECK(frag_alloc_contig(g, 1) == (size_t)-1, "alloc on full volume must fail");

    /* 删除第一个对象 -> 回收 [0,8)，恰好一段。 */
    size_t ret = frag_reclaim(g, a, 8);
    CHECK(ret == 8, "reclaim after delete ret=%zu", ret);
    CHECK(frag_segment_count(g) == 1, "after delete segments=%zu expect 1",
          frag_segment_count(g));
    CHECK(frag_free_blocks(g) == 8, "after delete free=%zu expect 8", frag_free_blocks(g));
    assert_matches_oracle(g, "alloc-lifecycle");

    /* 越界与零长必须被拒绝且不改变状态。 */
    CHECK(frag_reclaim(g, 60, 10) == (size_t)-1, "out-of-range reclaim accepted");
    CHECK(frag_reclaim(g, 0, 0) == (size_t)-1, "zero-length reclaim accepted");
    CHECK(frag_set_used(g, 100, 1) == 0, "out-of-range set_used accepted");
    CHECK(frag_free_blocks(g) == 8 && frag_segment_count(g) == 1, "state changed by rejected op");
    frag_destroy(g);
}

int main(void)
{
    printf("=== frag acceptance suite ===\n");
    test_legacy_trim();
    test_10k_reclaims(4096);   /* 条件 6：逐步预言机 */
    test_10k_reclaims(128);    /* 小规格再跑一轮，覆盖频繁合并/重叠 */
    test_size_sweep();
    test_story_numbers();
    test_alloc_path();

    printf("\n=== result: checks=%d failures=%d ===\n", g_checks, g_failures);
    if (g_failures == 0) {
        printf("FRAG_ACCEPTANCE PASS\n");
        return 0;
    }
    printf("FRAG_ACCEPTANCE FAIL\n");
    return 1;
}
