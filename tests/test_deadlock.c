#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "deadlock.h"

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, msg); failures++; } \
} while (0)

/* 可复现的随机数（xorshift64） */
static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) {
    uint64_t x = rng_state;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    rng_state = x;
    return x;
}
static int rnd_below(int n) { return (int)(rnd() % (uint64_t)n); }

/* 参考实现：Warshall 传递闭包，只用于 V<=64 的小图，
 * 与 src 里的 DFS 互相独立，用来交叉验证随机图。 */
static int ref_cycle_small(const dlgraph_t *g, int V) {
    uint64_t reach[64];
    memset(reach, 0, sizeof reach);
    for (int i = 0; i < g->n; i++)
        reach[g->e[i].from] |= 1ull << g->e[i].to;
    for (int k = 0; k < V; k++)
        for (int i = 0; i < V; i++)
            if ((reach[i] >> k) & 1) reach[i] |= reach[k];
    for (int i = 0; i < V; i++)
        if ((reach[i] >> i) & 1) return 1;
    return 0;
}

/* 从 start 开始铺一条 len 跳的环；len==1 即自环 */
static void add_cycle(dlgraph_t *g, int start, int len) {
    for (int i = 0; i < len; i++)
        dl_wait(g, start + i, start + (i + 1) % len);
}

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static dlgraph_t g;

static void test_fixed(void) {
    dl_init(&g);
    CHECK(dl_cycle(&g) == 0, "empty graph must have no cycle");

    dl_init(&g); dl_wait(&g, 5, 5);
    CHECK(dl_cycle(&g) == 1, "self-loop must be detected");

    dl_init(&g); dl_wait(&g, 1, 2); dl_wait(&g, 2, 1);
    CHECK(dl_cycle(&g) == 1, "2-cycle must be detected");

    dl_init(&g); dl_wait(&g, 1, 2); dl_wait(&g, 2, 3); dl_wait(&g, 3, 1);
    CHECK(dl_cycle(&g) == 1, "3-cycle must be detected");

    dl_init(&g);
    dl_wait(&g, 0, 1); dl_wait(&g, 1, 2); dl_wait(&g, 2, 3); dl_wait(&g, 3, 0);
    CHECK(dl_cycle(&g) == 1, "4-cycle must be detected");

    dl_init(&g);
    dl_wait(&g, 0, 1); dl_wait(&g, 1, 2); dl_wait(&g, 2, 3);
    CHECK(dl_cycle(&g) == 0, "plain chain must have no cycle");

    dl_init(&g);
    dl_wait(&g, 0, 1); dl_wait(&g, 0, 2); dl_wait(&g, 1, 3); dl_wait(&g, 2, 3);
    CHECK(dl_cycle(&g) == 0, "diamond DAG must have no cycle");

    dl_init(&g); /* 环上带尾巴和旁枝 */
    dl_wait(&g, 9, 0);
    dl_wait(&g, 0, 1); dl_wait(&g, 1, 2); dl_wait(&g, 2, 0);
    dl_wait(&g, 2, 3); dl_wait(&g, 3, 4);
    CHECK(dl_cycle(&g) == 1, "cycle with tail and branches must be detected");

    dl_init(&g); /* 重复边不改变结论 */
    dl_wait(&g, 1, 2); dl_wait(&g, 1, 2); dl_wait(&g, 2, 1); dl_wait(&g, 2, 1);
    CHECK(dl_cycle(&g) == 1, "2-cycle with duplicate edges must be detected");
}

/* 线程数 3..1024 每一档：两跳环、三跳环、N 跳环、自环能报，无环链不报 */
static void test_thread_count_sweep(void) {
    int bad = 0, first = -1;
    for (int N = 3; N <= DL; N++) {
        int ok = 1;
        dl_init(&g); dl_wait(&g, 0, 1); dl_wait(&g, 1, 0);
        ok &= dl_cycle(&g) == 1;
        dl_init(&g); dl_wait(&g, 0, 1); dl_wait(&g, 1, 2); dl_wait(&g, 2, 0);
        ok &= dl_cycle(&g) == 1;
        dl_init(&g); add_cycle(&g, 0, N);
        ok &= dl_cycle(&g) == 1;
        dl_init(&g); dl_wait(&g, N - 1, N - 1);
        ok &= dl_cycle(&g) == 1;
        dl_init(&g);
        for (int i = 0; i + 1 < N; i++) dl_wait(&g, i, i + 1);
        ok &= dl_cycle(&g) == 0;
        if (!ok) { bad++; if (first < 0) first = N; }
    }
    if (bad) printf("FAIL: thread-count sweep failed at %d tiers, first N=%d\n", bad, first);
    failures += bad;
}

/* 环长 1..线程数 每一档都能检出（N 从 1 到 1024 全覆盖） */
static void test_cycle_length_sweep(void) {
    int bad = 0, firstN = -1, firstL = -1;
    for (int N = 1; N <= DL; N++) {
        for (int L = 1; L <= N; L++) {
            dl_init(&g);
            add_cycle(&g, 0, L);
            if (dl_cycle(&g) != 1) {
                bad++;
                if (firstN < 0) { firstN = N; firstL = L; }
            }
        }
    }
    if (bad) printf("FAIL: cycle-length sweep missed %d, first N=%d L=%d\n", bad, firstN, firstL);
    failures += bad;
}

/* 一万个随机等待图：小图与参考实现比对（漏报、误报都算失败），
 * 大图按构造保证结论（纯 DAG 必无环、埋环必有环）。 */
static void test_random_graphs(void) {
    int bad = 0;
    for (int it = 0; it < 10000; it++) {
        int kind = it % 3, expect;
        dl_init(&g);
        if (kind == 0) {
            int V = 1 + rnd_below(64);
            int E = rnd_below(3 * V + 1);
            for (int i = 0; i < E; i++) dl_wait(&g, rnd_below(V), rnd_below(V));
            expect = ref_cycle_small(&g, V);
        } else if (kind == 1) {
            int V = 2 + rnd_below(DL - 1);
            int E = rnd_below(2 * V + 1);
            for (int i = 0; i < E; i++) {
                int a = rnd_below(V), b = rnd_below(V);
                if (a == b) continue;
                if (a > b) { int t = a; a = b; b = t; }
                dl_wait(&g, a, b); /* 只从小往大连边，必是 DAG */
            }
            expect = 0;
        } else {
            int V = 1 + rnd_below(DL);
            int L = 1 + rnd_below(V);
            add_cycle(&g, rnd_below(V - L + 1), L);
            int extra = rnd_below(2 * V + 1);
            for (int i = 0; i < extra && g.n < DL_MAXE; i++) {
                int a = rnd_below(V), b = rnd_below(V);
                if (a != b) dl_wait(&g, a, b);
            }
            expect = 1;
        }
        int got = dl_cycle(&g);
        if (got != expect) {
            if (bad < 5)
                printf("FAIL: random graph it=%d kind=%d expect=%d got=%d\n",
                       it, kind, expect, got);
            bad++;
        }
    }
    if (bad) printf("FAIL: %d/10000 random graphs misdetected\n", bad);
    failures += bad;
}

/* sanitizer 构建只做测量不硬卡阈值：-O0 + 插桩本身远超 200us，
 * 性能指标针对正常构建。 */
#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || \
    __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define DL_SANITIZED 1
#else
#define DL_SANITIZED 0
#endif

/* 检测一次不超过 200us：满边无环图（必须全图遍历）和满边有环图各测 */
static void test_timing(void) {
    for (int cyc = 0; cyc < 2; cyc++) {
        dl_init(&g);
        if (cyc) add_cycle(&g, 0, DL);
        while (g.n < DL_MAXE) { /* 填满边；无环时只从小往大连 */
            int a = rnd_below(DL), b = rnd_below(DL);
            if (!cyc) {
                if (a == b) continue;
                if (a > b) { int t = a; a = b; b = t; }
            }
            if (dl_wait(&g, a, b) == 0) break;
        }
        int runs = 200;
        double total = 0, mx = 0;
        volatile int sink = 0;
        for (int r = 0; r < runs; r++) {
            double t0 = now_us();
            sink += dl_cycle(&g);
            double t1 = now_us();
            total += t1 - t0;
            if (t1 - t0 > mx) mx = t1 - t0;
        }
        (void)sink;
        printf("timing %s: edges=%d avg=%.1fus max=%.1fus (limit 200us%s)\n",
               cyc ? "cyclic" : "acyclic", g.n, total / runs, mx,
               DL_SANITIZED ? ", measured only under sanitizers" : "");
        if (!DL_SANITIZED)
            CHECK(total / runs < 200.0, "detection slower than 200us");
    }
}

int main(void) {
    test_fixed();
    test_thread_count_sweep();
    test_cycle_length_sweep();
    test_random_graphs();
    test_timing();
    if (failures) { printf("deadlock: %d failure(s)\n", failures); return 1; }
    printf("deadlock: all checks passed "
           "(fixed cases, threads 3..%d, cycle lengths 1..N, 10000 random graphs, timing)\n",
           DL);
    return 0;
}
