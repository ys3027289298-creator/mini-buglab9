#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <time.h>
#include "filelock.h"

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

/* 各档区间长度：1 字节到 1 兆字节，逐档翻倍 */
static const int LENS[] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024,
                           4096, 16384, 65536, 262144, 1048576};
#define NLEN (int)(sizeof(LENS)/sizeof(LENS[0]))

/* 单线程语义：前四条规则 + 解锁精确匹配 */
static void test_semantics(void) {
    printf("[1] 锁语义四条规则\n");
    for (int k = 0; k < NLEN; k++) {
        int L = LENS[k];
        fltab_t t; fl_init(&t);

        /* 规则2：不重叠的写锁可共存（相邻半开区间也算不重叠） */
        CHECK(fl_lock(&t, 0, L, FL_WR, 1) == 1, "first write lock");
        CHECK(fl_lock(&t, L, L, FL_WR, 2) == 1, "non-overlapping write must coexist");
        CHECK(fl_holders(&t) == 2, "two holders on disjoint ranges");
        fl_unlock(&t, 0, L, 1); fl_unlock(&t, L, L, 2);
        CHECK(fl_holders(&t) == 0, "unlock all");

        /* 规则1：重叠的写锁不能同时存在 */
        fl_init(&t);
        CHECK(fl_lock(&t, 0, L, FL_WR, 1) == 1, "write A");
        CHECK(fl_lock(&t, L - 1, L, FL_WR, 2) == 0, "overlapping write must be rejected");
        CHECK(fl_lock(&t, 0, L, FL_WR, 3) == 0, "fully covered write must be rejected");
        CHECK(fl_holders(&t) == 1, "overlapping write added no holder");

        /* 规则4：读-写重叠只能有一把（写在、读拒；读在、写拒） */
        CHECK(fl_lock(&t, 0, L, FL_RD, 4) == 0, "read overlapping write rejected");
        fl_init(&t);
        CHECK(fl_lock(&t, 0, L, FL_RD, 1) == 1, "read A");
        CHECK(fl_lock(&t, 0, L, FL_WR, 2) == 0, "write overlapping read rejected");

        /* 规则3：读-读重叠可共存 */
        CHECK(fl_lock(&t, 0, L, FL_RD, 3) == 1, "second overlapping read must coexist");
        CHECK(fl_holders(&t) == 2, "two readers coexist");

        /* 不重叠的写与读不互斥 */
        CHECK(fl_lock(&t, L, L, FL_WR, 5) == 1, "write on disjoint range ok with readers");
    }

    /* fl_conflict 必须真正按区间+类型判定，不能见到锁就报冲突 */
    fltab_t t; fl_init(&t);
    fl_lock(&t, 0, 100, FL_WR, 1);
    CHECK(fl_conflict(&t, 100, 100, FL_WR) == 0, "conflict: disjoint range is free");
    CHECK(fl_conflict(&t, 50, 10, FL_RD) == 1, "conflict: read overlaps write");
    CHECK(fl_conflict(&t, 50, 10, FL_WR) == 1, "conflict: write overlaps write");

    /* 解锁必须 start+len+pid 三者匹配；len 被忽略会误解锁。
     * 两把锁放在不同区间，只验证匹配规则，不掺进语义冲突。 */
    fl_init(&t);
    fl_lock(&t, 0, 100, FL_WR, 7);
    fl_lock(&t, 200, 50, FL_RD, 8);
    CHECK(fl_holders(&t) == 2, "two disjoint locks present");
    CHECK(fl_unlock(&t, 0, 999, 7) == 0, "unlock with wrong len rejected");
    CHECK(fl_holders(&t) == 2, "wrong-len unlock removed nothing");
    CHECK(fl_unlock(&t, 0, 100, 99) == 0, "unlock with wrong pid rejected");
    CHECK(fl_unlock(&t, 0, 100, 7) == 1, "exact match unlock succeeds");
    CHECK(fl_holders(&t) == 1, "only matching lock released");
}

/* 性能：加锁/解锁各 <= 50 微秒（取一万次平均，远低于上限） */
static void test_latency(void) {
    printf("[2] 加锁/解锁延迟（上限各 50us）\n");
    fltab_t t; fl_init(&t);
    enum { N = 10000 };
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < N; i++) {
        if (fl_lock(&t, 0, 100, FL_WR, 1) != 1) { CHECK(0, "lock in latency loop"); break; }
        if (fl_unlock(&t, 0, 100, 1) != 1) { CHECK(0, "unlock in latency loop"); break; }
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    double total_us = (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3;
    double per_op = total_us / (2.0 * N);         /* 一次加锁或一次解锁 */
    printf("  平均每次加锁/解锁: %.3f us\n", per_op);
    CHECK(per_op <= 50.0, "per-op latency exceeds 50us");
}

/* 并发压测：锁表由调用方用一把互斥串行化（对应服务端写入路径的表锁）。
 * 每轮所有线程抢同一重叠区间的写锁，至多一个成功，且持有者数始终 <= 区间数。 */
static fltab_t g_tab;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t g_bar;
static volatile int g_thr_fail = 0;

#define THR 8
#define ROUNDS 10000

static void *worker_overlap(void *arg) {
    int id = *(int *)arg;
    for (int r = 0; r < ROUNDS; r++) {
        pthread_barrier_wait(&g_bar);            /* 同时发起，制造真竞态窗口 */
        pthread_mutex_lock(&g_mtx);
        int got = fl_lock(&g_tab, 500, 64, FL_WR, 100 + id);
        if (got) {
            int h = fl_holders(&g_tab);
            if (h != 1) g_thr_fail = 1;          /* 重叠写锁同时存在即坏 */
            if (fl_unlock(&g_tab, 500, 64, 100 + id) != 1) g_thr_fail = 1;
        }
        pthread_mutex_unlock(&g_mtx);
    }
    return NULL;
}

/* 不重叠区间：每个线程独立一段，全部应成功，持有者数 <= 区间数(=THR) */
static void *worker_disjoint(void *arg) {
    int id = *(int *)arg;
    pthread_barrier_wait(&g_bar);
    pthread_mutex_lock(&g_mtx);
    int got = fl_lock(&g_tab, id * 128, 64, FL_WR, 200 + id);
    if (!got) g_thr_fail = 1;
    if (fl_holders(&g_tab) > THR) g_thr_fail = 1;
    pthread_mutex_unlock(&g_mtx);
    return NULL;
}

static void test_concurrency(void) {
    printf("[3] 连续一万轮并发：重叠写锁不得同时存在\n");
    pthread_t th[THR]; int ids[THR];
    pthread_barrier_init(&g_bar, NULL, THR);

    fl_init(&g_tab);
    for (int i = 0; i < THR; i++) { ids[i] = i; pthread_create(&th[i], NULL, worker_overlap, &ids[i]); }
    for (int i = 0; i < THR; i++) pthread_join(th[i], NULL);
    CHECK(g_thr_fail == 0, "overlapping write coexisted or unlock failed under race");
    CHECK(fl_holders(&g_tab) == 0, "table empty after overlap stress");

    printf("[4] 并发不重叠写锁全部成功，持有者数 <= 区间数\n");
    g_thr_fail = 0;
    fl_init(&g_tab);
    for (int i = 0; i < THR; i++) { ids[i] = i; pthread_create(&th[i], NULL, worker_disjoint, &ids[i]); }
    for (int i = 0; i < THR; i++) pthread_join(th[i], NULL);
    CHECK(g_thr_fail == 0, "disjoint lock failed or holder count exceeded range count");
    CHECK(fl_holders(&g_tab) == THR, "all disjoint holders present");
    pthread_barrier_destroy(&g_bar);
}

/* 各档长度下的不变量：持有者数不超过区间数（存活锁数 <= 已申请的不同区间数） */
static void test_holder_bound(void) {
    printf("[5] 1B~1MB 各档：持有者数 <= 区间数\n");
    for (int k = 0; k < NLEN; k++) {
        int L = LENS[k];
        fltab_t t; fl_init(&t);
        int ranges = 0;
        for (int s = 0; s < FL_SLOTS && s * (long)L < (long)L * FL_SLOTS; s++) {
            if (fl_lock(&t, s * L, L, FL_RD, s + 1) == 1) ranges++;
            CHECK(fl_holders(&t) <= ranges, "holders exceed number of ranges");
        }
        CHECK(fl_holders(&t) <= FL_SLOTS, "holders exceed slot/range capacity");
    }
}

int main(void) {
    test_semantics();
    test_latency();
    test_concurrency();
    test_holder_bound();
    if (failures) { printf("\nfilelock: %d CHECK(S) FAILED\n", failures); return 1; }
    printf("\nfilelock: all checks passed (lens=%d grades, overlap stress=%d rounds x %d thr)\n",
           NLEN, ROUNDS, THR);
    return 0;
}
