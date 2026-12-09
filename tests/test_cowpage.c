#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include <strings.h>
#include "cowpage.h"

/* 写时复制回归：共享页先分裂后写，独占页原地写。
 * 判据对应任务要求的六条 + 三引用变体。 */

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); failures++; } \
} while (0)

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* 页大小档位：4 MiB..64 MiB 逐 MiB 全覆盖 */
static unsigned SIZES[(64 - 4) + 1];
#define NSIZES (int)(sizeof SIZES / sizeof SIZES[0])

/* 判据 1/2/3/5/6：前四条语义在每一档页大小下都成立。 */
static void test_sizes(void) {
    for (int k = 0; k < NSIZES; k++) SIZES[k] = (unsigned)(k + 4) << 20;
    for (int k = 0; k < NSIZES; k++) {
        if (!cow_page_set_bytes(SIZES[k])) {
            CHECK(0, "cow_page_set_bytes accepts 4..64 MiB"); /* 逐 MiB */
            continue;
        }

        /* 判据 1+2：共享页写时先分裂，分裂后两处值不同 */
        cow_t a, b;
        cow_init(&a, 100);
        b = a;                       /* 句柄拷贝：基线演示的共享方式 */
        CHECK(cow_ref(&a) == 2, "shared page has ref=2 after handle copy");
        unsigned long s0 = cow_splits();
        CHECK(cow_write(&a, 200) == 1, "write shared page succeeds");
        CHECK(cow_splits() == s0 + 1, "shared write splits once (G1)");
        CHECK(cow_get(&a) == 200, "writer sees new value");
        CHECK(cow_get(&b) == 100, "other holder keeps old value (G2)");
        CHECK(cow_page_id(&a) != cow_page_id(&b), "split gives writer a new page");

        /* 判据 3：分裂后两处引用数各自回到 1 */
        CHECK(cow_ref(&a) == 1, "writer ref back to 1 after split (G3)");
        CHECK(cow_ref(&b) == 1, "other holder ref back to 1 after split (G3)");

        /* 判据 4：写独占页不分裂，原地写 */
        s0 = cow_splits();
        int id_before = cow_page_id(&a);
        CHECK(cow_write(&a, 300) == 1, "exclusive write succeeds");
        CHECK(cow_splits() == s0, "exclusive write does not split (G4)");
        CHECK(cow_get(&a) == 300, "exclusive writer sees own value");
        CHECK(cow_page_id(&a) == id_before, "exclusive write keeps page identity");
        CHECK(cow_get(&b) == 100, "exclusive write leaves other holder untouched");

        /* 判据 5（三引用变体）：改其中一处，另两处读到旧值 */
        cow_t x, y, z;
        cow_init(&x, 7);
        y = x;                       /* 第二个引用来自句柄拷贝 */
        cow_hold(&z, &x);            /* 第三个引用显式注册 */
        CHECK(cow_ref(&x) == 3, "page shared by three refs");
        CHECK(cow_write(&x, 42) == 1, "write one of three refs");
        CHECK(cow_get(&x) == 42, "writer sees new value (G5)");
        CHECK(cow_get(&y) == 7 && cow_get(&z) == 7, "other two hold old value (G5)");
        CHECK(cow_ref(&x) == 1, "writer alone on its page");
        CHECK(cow_ref(&y) == 2 && cow_ref(&z) == 2, "other two still share old page");

        cow_destroy(&a); cow_destroy(&b);
        cow_destroy(&x); cow_destroy(&y); cow_destroy(&z);
    }
    CHECK(cow_page_set_bytes(COW_MIN_PAGE_BYTES) == 1, "restore default size");
}

/* 判据 4（耗时）+ 判据 6：连续写一万个共享页，不串、单次写 <=100ns。 */
static void test_bulk(void) {
    enum { N = 10000, ROUNDS = 9 };
    static cow_t a[N], b[N];
    static int b_expect[N];         /* b 在每轮写入前应看到的值 */
    static double round_ns[ROUNDS]; /* 每轮的单次写耗时，取中位数抗调度抖动 */
    /* 上一轮遗留的句柄指向已合并/换过的页，先清空，否则 rebuild 时
     * destroy 旧 b 会把新 a 的共享引用一起减掉。 */
    bzero(a, sizeof a);
    bzero(b, sizeof b);

    double per = 0.0;
    int ok = 1;
    for (int r = 0; r < ROUNDS && ok; r++) {
        /* 每轮都从干净状态重建一万块共享页（重建不计时）。 */
        for (int i = 0; i < N; i++) {
            cow_destroy(&a[i]);
            cow_destroy(&b[i]);
            cow_init(&a[i], i);
            if (!cow_ref(&a[i])) { ok = 0; break; }
            b[i] = a[i];             /* 句柄拷贝，页由两处共享 */
            b_expect[i] = i;
            if (cow_ref(&a[i]) != 2) { ok = 0; break; }
        }
        if (!ok) break;

        double t0 = now_ns();
        for (int i = 0; i < N; i++)
            if (!cow_write(&a[i], 1000000 + r * N + i)) { ok = 0; break; }
        double t1 = now_ns();
        round_ns[r] = (t1 - t0) / N;

        /* 没有一次串：写者读到新值，另一处读到写入前的旧值；
         * 分裂之后两处的引用数各自回到 1。 */
        for (int i = 0; i < N; i++) {
            if (cow_get(&a[i]) != 1000000 + r * N + i ||
                cow_get(&b[i]) != b_expect[i] ||
                cow_ref(&a[i]) != 1 || cow_ref(&b[i]) != 1) { ok = 0; break; }
        }
    }
    /* 取中位数：偶发调度抢占会把某一轮平均值拉到一百纳秒以上，
     * 单次写的实际开销仍是几十纳秒。 */
    for (int i = 1; i < ROUNDS; i++)
        for (int j = i; j > 0 && round_ns[j] < round_ns[j - 1]; j--) {
            double t = round_ns[j]; round_ns[j] = round_ns[j - 1]; round_ns[j - 1] = t;
        }
    per = round_ns[ROUNDS / 2];
    CHECK(ok, "10000 shared writes never cross (G6)");

    printf("cowpage: shared write %.1f ns/op (<=100), page=%u bytes\n",
           per, cow_page_bytes());
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    printf("cowpage: sanitizer build, timing not enforced\n");
    (void)per;
#else
    CHECK(per <= 100.0, "shared write under 100ns (G4b)");
#endif

    for (int i = 0; i < N; i++) { cow_destroy(&a[i]); cow_destroy(&b[i]); }
}

/* 附加：句柄销毁后页可复用，且不会串到旧值。 */
static void test_lifecycle(void) {
    cow_t a, b;
    cow_init(&a, 1);
    b = a;                        /* 句柄拷贝，两处共享一块页 */
    int id = cow_page_id(&b);
    cow_destroy(&a);
    CHECK(cow_ref(&b) == 1, "destroy drops one ref");
    cow_destroy(&b);
    cow_t c;
    cow_init(&c, 2);
    CHECK(cow_page_id(&c) == id, "freed page reused from pool");
    CHECK(cow_get(&c) == 2 && !cow_dirty(&c), "reused page is clean");
    cow_destroy(&c);
}

int main(void) {
    test_sizes();
    test_bulk();
    test_lifecycle();

    printf("cowpage: %d failure(s)\n", failures);
    return failures != 0;
}
