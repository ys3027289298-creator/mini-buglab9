#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "segpick.h"

/* 原始演示场景：三个空闲段，热度 1/9/5，应选中最冷的下标 0 */
static void test_demo(void) {
    seg_t s[3] = {{100, 1}, {100, 9}, {100, 5}};
    int p = seg_pick(s, 3);
    printf("segpick demo: picked=%d (expect 0, coldest)\n", p);
    assert(p == 0);
}

/* 没有空闲段：全满、单段已满、空表都返回 -1 */
static void test_no_free(void) {
    seg_t full[3] = {{0, 1}, {0, 9}, {0, 5}};
    assert(seg_pick(full, 3) == -1);
    seg_t one[1] = {{0, 7}};
    assert(seg_pick(one, 1) == -1);
    assert(seg_pick(NULL, 0) == -1);
    printf("segpick no-free: all full / empty table -> -1 ok\n");
}

/* 给定布局下的选择契约：
   1) 选中段必须空闲 (free>0)；
   2) 选中段必须是全部空闲段里 hot 最小的，平手取最小下标；
   3) 正在写的段 writer（热度最高）不被选中。 */
static void verify(const seg_t *s, int n, int writer, int p) {
    assert(p >= 0 && p < n);
    assert(s[p].free > 0);
    assert(p != writer);
    for (int j = 0; j < n; j++) {
        if (s[j].free <= 0) continue;
        assert(s[p].hot <= s[j].hot);
        if (s[j].hot == s[p].hot)
            assert(p <= j); /* 平手保留最小下标，结果确定 */
    }
}

/* 段数 n 从 3 扫到 1024，空闲段数 k 从 1 扫到 n-1，每一档都验证前三条。
   满段故意给很低的热度，确认“冷但已满”的段也不会被选中。 */
static void test_grid(void) {
    seg_t *s = malloc((size_t)1024 * sizeof(*s));
    assert(s);
    long cells = 0;
    for (int n = 3; n <= 1024; n++) {
        for (int k = 1; k <= n - 1; k++) {
            int writer = (n + k) % n; /* 写者位置随档位变化，覆盖每个下标 */
            int need = k;
            int expect = -1;
            for (int i = 0; i < n; i++) {
                if (i == writer) {
                    s[i].free = 0;
                    s[i].hot = 1000000; /* 正在写：非空闲且热度最高 */
                    continue;
                }
                if (need > 0) {
                    s[i].free = 100;
                    s[i].hot = (i * 7 + n + k) % 97; /* 刻意制造平手 */
                    if (expect < 0 || s[i].hot < s[expect].hot)
                        expect = i; /* 升序扫描 + 严格小于 = 最冷且下标最小 */
                    need--;
                } else {
                    s[i].free = 0;
                    s[i].hot = 0; /* 满且冷：不得被选中 */
                }
            }
            int p = seg_pick(s, n);
            assert(p == expect);
            verify(s, n, writer, p);
            cells++;
        }
    }
    free(s);
    printf("segpick grid: %ld (n,k) cells across n=3..1024 all ok\n", cells);
}

/* 随机布局补充：随机段数/空闲数/热度，含平手与满段 */
static void test_random(unsigned seed, int trials) {
    srand(seed);
    for (int t = 0; t < trials; t++) {
        int n = 3 + rand() % 1022;
        seg_t *s = malloc((size_t)n * sizeof(*s));
        assert(s);
        int writer = rand() % n;
        int free_cnt = 0;
        for (int i = 0; i < n; i++) {
            if (i == writer) {
                s[i].free = 0;
                s[i].hot = 1000000;
            } else if (rand() % 2 == 0 && free_cnt < n - 1) {
                s[i].free = 1 + rand() % 1000;
                s[i].hot = rand() % 1000;
                free_cnt++;
            } else {
                s[i].free = 0;
                s[i].hot = rand() % 1000;
            }
        }
        if (free_cnt == 0) { /* 保证至少一个空闲段可挑 */
            int i = (writer + 1) % n;
            s[i].free = 1;
            s[i].hot = rand() % 1000;
            free_cnt++;
        }
        int p = seg_pick(s, n);
        verify(s, n, writer, p);

        /* 挑中后立刻置为非空闲：下一次选择不得再返回同一段 */
        s[p].free = 0;
        int q = seg_pick(s, n);
        assert(q != p);
        if (q >= 0)
            verify(s, n, writer, q);
        free(s);
    }
    printf("segpick random: %d random layouts (n up to 1024) ok\n", trials);
}

/* 轮换压测：模拟段满 -> 挑空闲段 -> 立刻占用 -> 旧段回收，
   连续 rounds 轮，任何一轮都不得挑中正在写的段，也不得重复挑中。 */
static void test_rotation(int n, int rounds) {
    seg_t *s = calloc((size_t)n, sizeof(*s));
    assert(s);
    for (int i = 0; i < n; i++) {
        s[i].free = 1;
        s[i].hot = 0;
    }
    int writer = 0;
    s[writer].free = 0;
    s[writer].hot = 1000000; /* 0 号段正在写 */

    for (int r = 0; r < rounds; r++) {
        int p = seg_pick(s, n);
        assert(p >= 0 && p != writer);       /* 不挑正在写的段 */
        assert(s[p].free > 0);               /* 挑的是空闲段 */

        s[p].free = 0;                       /* 挑中即刻不再空闲 */
        int again = seg_pick(s, n);
        assert(again != p);                  /* 别的写者拿不到同一段 */

        s[p].hot = 1000000;                  /* 该段成为新的当前写者 */
        writer = p;

        /* 回收一个非写者的满段（段文件落对象存储后复用）。
           空闲段只剩一个时，可回收的恰好是刚退下来的旧写者，这是正常的。 */
        for (int i = 0; i < n; i++) {
            if (i != writer && s[i].free == 0) {
                s[i].free = 1;
                s[i].hot = (r + i) % 7;      /* 回收段热度低 */
                break;
            }
        }
    }
    free(s);
    printf("segpick rotation: n=%d, %d rounds, never picked writer ok\n",
           n, rounds);
}

/* 延迟测量：信息性指标。当前接口是对数组的 O(n) 线性扫描，
   实测各档段数下的单次耗时，不做硬性断言以免 CI 抖动。 */
static void test_latency(void) {
    seg_t *s = malloc((size_t)1024 * sizeof(*s));
    assert(s);
    const int sizes[] = {3, 16, 256, 1024};
    for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
        int n = sizes[k];
        long iters = n <= 16 ? 1000000 : 100000;
        for (int i = 0; i < n; i++) {
            s[i].free = 1;
            s[i].hot = i;
        }
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int sink = 0;
        for (long it = 0; it < iters; it++)
            sink += seg_pick(s, n);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ns = (double)(t1.tv_sec - t0.tv_sec) * 1e9 +
                    (double)(t1.tv_nsec - t0.tv_nsec);
        printf("segpick latency: n=%4d  %.1f ns/call (sink=%d)\n",
               n, ns / (double)iters, sink);
    }
    free(s);
}

int main(void) {
    test_demo();
    test_no_free();
    test_grid();
    test_random(20261210u, 2000);
    test_rotation(3, 10000);
    test_rotation(4, 10000);
    test_rotation(5, 10000);
    test_rotation(17, 10000);
    test_rotation(64, 10000);
    test_rotation(255, 10000);
    test_rotation(1024, 10000);
    test_latency();
    printf("segpick: ALL TESTS PASSED\n");
    return 0;
}
