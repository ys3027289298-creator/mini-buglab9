#include <stdio.h>
#include <time.h>
#include "replicasync.h"

static int fails = 0;
static void check(const char *what, int ok) {
    if (!ok) { printf("FAIL %s\n", what); fails++; }
}

/* 单次同步的平均耗时（纳秒）；取多轮中的最小值以排除调度抖动。 */
static double per_sync_ns(unsigned reps) {
    double best = 1e30;
    for (int round = 0; round < 5; round++) {
        rep_t r;
        rep_init(&r);
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (unsigned i = 0; i < reps; i++) rep_sync(&r, i);
        clock_gettime(CLOCK_MONOTONIC, &b);
        double ns = (double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec);
        if (ns / reps < best) best = ns / reps;
    }
    return best;
}

/* 空转同样的次数，测出两次 clock_gettime 之外自身的推进开销。 */
static double timer_overhead_ns(unsigned reps) {
    double best = 1e30;
    for (int round = 0; round < 5; round++) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (unsigned i = 0; i < reps; i++) { __asm__ __volatile__("" ::: "memory"); }
        clock_gettime(CLOCK_MONOTONIC, &b);
        double ns = (double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec);
        if (ns / reps < best) best = ns / reps;
    }
    return best;
}

int main(void) {
    /* 1. 初始位置为零；只增不减；比当前位置小的同步被拒绝。 */
    rep_t r;
    rep_init(&r);
    check("pos starts at 0", rep_pos(&r) == 0);
    check("sync 100 accepted", rep_sync(&r, 100) == 1 && rep_pos(&r) == 100);
    check("sync 50 rejected", rep_sync(&r, 50) == 0 && rep_pos(&r) == 100);
    check("sync 99 rejected", rep_sync(&r, 99) == 0 && rep_pos(&r) == 100);
    check("sync 0 rejected once valid", rep_sync(&r, 0) == 0 && rep_pos(&r) == 100);
    check("sync 101 accepted", rep_sync(&r, 101) == 1 && rep_pos(&r) == 101);

    /* 3. 位置相等时同步不改变什么：返回成功，位置与状态都保持原样。 */
    rep_t before = r;
    check("equal sync reports success", rep_sync(&r, rep_pos(&r)) == 1);
    check("equal sync leaves position unchanged",
          rep_pos(&r) == rep_pos(&before) && r.lsn == before.lsn && r.valid == before.valid);

    /* 2. 主本位置走 1..1000 的每一档：同步后副本位置等于主本，且从不后退。 */
    {
        int bad = 0;
        unsigned prev = 0;
        rep_init(&r);
        for (unsigned m = 1; m <= 1000; m++) {
            int ok = rep_sync(&r, m);
            if (!ok || rep_pos(&r) != m || rep_pos(&r) < prev) bad++;
            prev = rep_pos(&r);
        }
        check("main seq 1..1000: sync lands on main pos, never backtracks", bad == 0);
    }

    /* 4. 连续同步一万次之后位置与主本相符。主本序列严格递增，其中夹带等值同步。 */
    {
        int bad = 0;
        unsigned main_pos = 0;
        rep_init(&r);
        for (unsigned i = 0; i < 10000; i++) {
            unsigned target = main_pos + (i % 3u);  /* 每步前进 0..2，绝不后退 */
            int ok = rep_sync(&r, target);
            if (!ok || rep_pos(&r) != target) bad++;
            main_pos = target;
        }
        check("10000 sequential syncs end exactly at main pos",
              bad == 0 && rep_pos(&r) == main_pos);
    }

    /* 5. 条数从 1 改到 1000000 的每一档：只增、拒绝回退、同步后等于主本。 */
    {
        int bad = 0;
        rep_init(&r);
        for (unsigned n = 1; n <= 1000000; n++) {
            int ok = rep_sync(&r, n);
            if (!ok || rep_pos(&r) != n) { bad++; break; }
            /* 从当前位置往回的同步必须被拒绝且不移动。 */
            unsigned back = n > 1 ? n / 2 : 0;
            if (n > 1) {
                if (rep_sync(&r, back) != 0 || rep_pos(&r) != n) { bad++; break; }
            }
        }
        check("count sweep 1..1000000: monotonic, rejects backstep, equals main",
              bad == 0 && rep_pos(&r) == 1000000);
    }

    /* 6. 主本序号从 1 改到 100001 的每一档：只增、拒绝回退。 */
    {
        int bad = 0;
        unsigned prev = 0;
        rep_init(&r);
        for (unsigned m = 1; m <= 100001; m++) {
            int ok = rep_sync(&r, m);
            if (!ok || rep_pos(&r) != m || rep_pos(&r) < prev) { bad++; break; }
            if (m > 1 && (rep_sync(&r, m - 1) != 0 || rep_pos(&r) != m)) { bad++; break; }
            prev = m;
        }
        check("main seq sweep 1..100001: monotonic and rejects backstep",
              bad == 0 && rep_pos(&r) == 100001);
    }

    /* 7. 一次同步不超过 40ns：总耗时减掉计时器开销，再与预算比较。 */
    {
        double raw = per_sync_ns(20000);
        double overhead = timer_overhead_ns(20000);
        double net = raw > overhead ? raw - overhead : 0.0;
        printf("replicasync: per-sync raw=%.2fns timer=%.2fns net=%.2fns budget=40\n",
               raw, overhead, net);
        check("single sync under 40ns", net < 40.0);
    }

    printf("replicasync: %s (%d failures)\n", fails ? "FAILED" : "all checks passed", fails);
    return fails ? 1 : 0;
}
