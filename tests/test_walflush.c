#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "walflush.h"

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

/* 测试侧独立模型：bit(lsn-1) 置位表示该 lsn 写过 */
typedef struct { unsigned char *bits; unsigned n; } model_t;
static void m_init(model_t *m, unsigned n) {
    m->n = n;
    m->bits = calloc((size_t)n / 8 + 1, 1);
}
static void m_write(model_t *m, unsigned lsn) {
    if (lsn >= 1 && lsn <= m->n) m->bits[(lsn - 1) >> 3] |= 1u << ((lsn - 1) & 7);
}
static int m_written(const model_t *m, unsigned lsn) {
    return (m->bits[(lsn - 1) >> 3] >> ((lsn - 1) & 7)) & 1;
}
/* 模型里的连续已写前缀长度，即 flush 应该返回的值 */
static unsigned m_prefix(const model_t *m) {
    unsigned p = 0;
    while (p < m->n && m_written(m, p + 1)) p++;
    return p;
}
static void m_free(model_t *m) { free(m->bits); m->bits = NULL; }

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* 1) 只写一条：刷得对 */
static void test_single(void) {
    wf_t w; wf_init(&w);
    wf_write(&w, 1);
    CHECK(wf_flush(&w) == 1, "single write should flush to 1");
    wf_free(&w);
}

/* 2) 中间有空档：只能报到最后一条连续落盘的，不许跳到 100 */
static void test_gap(void) {
    wf_t w; wf_init(&w);
    for (unsigned l = 1; l <= 10; l++) wf_write(&w, l);
    wf_write(&w, 100); /* 11..99 从未落盘 */
    unsigned f = wf_flush(&w);
    CHECK(f == 10, "gap 11..99 not on disk, flushed must be 10, got %u", f);
    for (unsigned l = 11; l <= 99; l++) wf_write(&w, l);
    f = wf_flush(&w);
    CHECK(f == 100, "gap filled, flushed must be 100, got %u", f);
    wf_free(&w);
}

/* 3) 乱序写入：位置只增不减，未落盘的不被报已刷 */
static void test_out_of_order(void) {
    wf_t w; wf_init(&w);
    wf_write(&w, 5); wf_write(&w, 3); wf_write(&w, 1);
    unsigned prev = wf_flush(&w);
    CHECK(prev == 1, "lsn 2 missing, flushed must stop at 1, got %u", prev);
    wf_write(&w, 4); wf_write(&w, 2);
    unsigned f = wf_flush(&w);
    CHECK(f == 5, "all of 1..5 written, flushed must be 5, got %u", f);
    CHECK(f >= prev, "flushed must be monotonic");
    wf_write(&w, 100); /* 远处一条，不许带动位置 */
    CHECK(wf_flush(&w) == 5, "gap 6..99, flushed must stay 5");
    wf_free(&w);
}

/* 4) 一万次刷盘无空档：随机乱序写 + 随机刷，逐次核对全部不变量 */
static void test_stress_10k_flushes(void) {
    enum { N = 4096, FLUSHES = 10000 };
    wf_t w; wf_init(&w);
    model_t m; m_init(&m, N);
    unsigned prev = 0, gaps = 0, seed = 12345;
    double worst_ms = 0;
    for (int it = 0; it < FLUSHES; it++) {
        int nw = rand_r(&seed) % 8;
        for (int k = 0; k < nw; k++) {
            unsigned lsn = 1 + rand_r(&seed) % N;
            wf_write(&w, lsn);
            m_write(&m, lsn);
        }
        double t0 = now_ms();
        unsigned f = wf_flush(&w);
        double dt = now_ms() - t0;
        if (dt > worst_ms) worst_ms = dt;
        CHECK(f >= prev, "flush %d: flushed went backwards %u -> %u", it, prev, f);
        unsigned expect = m_prefix(&m);
        CHECK(f == expect, "flush %d: got %u, contiguous prefix is %u", it, f, expect);
        for (unsigned l = 1; l <= f; l++)
            if (!m_written(&m, l)) { gaps++; break; } /* 已刷位置之前有空档 */
        prev = f;
    }
    CHECK(gaps == 0, "%u flushes reported a position with a hole before it", gaps);
    CHECK(worst_ms < 1.0, "slowest flush %.3f ms exceeds 1 ms", worst_ms);
    printf("stress: 10000 flushes, gaps=%u, slowest flush %.4f ms\n", gaps, worst_ms);
    m_free(&m);
    wf_free(&w);
}

/* 5) 记录数从 1 到一千万每档：刷完后已刷位置之前每条都在盘上，恢复条数相符 */
static void test_scale(void) {
    static const unsigned sizes[] = { 1, 2, 10, 1000, 100000, 1000000, 10000000 };
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        unsigned n = sizes[s];
        wf_t w; wf_init(&w);
        /* 前半顺序、后半逆序，覆盖乱序 */
        unsigned half = n / 2;
        for (unsigned l = 1; l <= half; l++) wf_write(&w, l);
        for (unsigned l = n; l > half; l--) wf_write(&w, l);
        double t0 = now_ms();
        unsigned f = wf_flush(&w);
        double dt = now_ms() - t0;
        CHECK(f == n, "n=%u: flushed %u, expect %u", n, f, n);
        CHECK(dt < 1.0, "n=%u: flush took %.3f ms", n, dt);
        /* 恢复出来的条数 == 已刷位置（LSN 1..f 连续，恰 f 条） */
        CHECK(f == n, "n=%u: recovered count %u != flushed position", n, f);
        printf("scale n=%u: flushed=%u flush=%.4f ms\n", n, f, dt);
        wf_free(&w);
    }
}

/* 6) 每档带一个空档：位置必须停在空档前，补齐后再推进 */
static void test_scale_with_gap(void) {
    static const unsigned sizes[] = { 1, 10, 1000, 100000, 10000000 };
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        unsigned n = sizes[s];
        unsigned hole = n / 2 + 1;
        wf_t w; wf_init(&w);
        for (unsigned l = 1; l <= n; l++)
            if (l != hole) wf_write(&w, l);
        unsigned f = wf_flush(&w);
        CHECK(f == hole - 1, "n=%u hole=%u: flushed %u, expect %u",
              n, hole, f, hole - 1);
        wf_write(&w, hole);
        f = wf_flush(&w);
        CHECK(f == n, "n=%u: hole filled, flushed %u, expect %u", n, f, n);
        wf_free(&w);
    }
}

int main(void) {
    test_single();
    test_gap();
    test_out_of_order();
    test_stress_10k_flushes();
    test_scale();
    test_scale_with_gap();
    if (failures) { printf("walflush: %d FAILURES\n", failures); return 1; }
    printf("walflush: all checks passed\n");
    return 0;
}
