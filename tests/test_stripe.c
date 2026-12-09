#include <stdio.h>
#include <limits.h>
#include <time.h>
#include "stripe.h"

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); failures++; } \
    else { printf("ok: %s\n", msg); } \
} while (0)

#define NPLACES 10000000UL   /* 连续落一千万次 */

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(void) {
    setbuf(stdout, NULL);

    /* 判据 1：条带数为一时不崩；判据 4：所有块落到 0 号条带。
     * 覆盖 blk=0、常规块号、ULONG_MAX，确保取模路径上没有除零。 */
    int crash_safe = 1;
    unsigned long probes[] = {0, 1, 17, 4095, ULONG_MAX, ULONG_MAX - 1};
    for (unsigned i = 0; i < sizeof(probes)/sizeof(probes[0]); i++) {
        int s = stripe_of(probes[i], 1);
        if (s != 0) crash_safe = 0;
        if (!stripe_ok(probes[i], 1)) crash_safe = 0;
    }
    CHECK(crash_safe, "nstripes=1 不崩且所有块落 0 号条带");

    /* 非法配置（<=0）也不得触发除零，按单条带兜底。 */
    CHECK(stripe_of(12345, 0) == 0 && stripe_of(12345, -7) == 0,
          "nstripes<=0 兜底为 0 号条带，不除零");

    stripe_tab_t t;

    /* 判据 3：条带数从 1 到 1024 每一档都能落；
     * 判据 2：落出来的条带号在 [0, nstripes-1]。 */
    int sweep_ok = 1;
    for (int n = 1; n <= STRIPE_MAX; n++) {
        if (!stripe_init(&t, n)) { sweep_ok = 0; printf("  init failed n=%d\n", n); break; }
        for (unsigned long blk = 0; blk < 2048; blk++) {
            int s = stripe_place(&t, blk);
            if (s < 0 || s >= n || !stripe_ok(blk, n)) {
                sweep_ok = 0; printf("  oob n=%d blk=%lu s=%d\n", n, blk, s);
                break;
            }
        }
        if (!sweep_ok) break;
    }
    CHECK(sweep_ok, "1..1024 每档都能落且条带号不越界");

    /* 判据 6：连续落一千万次，没有一次越界。
     * 判据 7：条带号分布偏差不超过两成（用 64 条带，顺序块号应近乎均匀）。 */
    const int n = 64;
    stripe_init(&t, n);
    int oob = 0;
    double t0 = now_sec();
    for (unsigned long blk = 0; blk < NPLACES; blk++) {
        int s = stripe_place(&t, blk);
        if (s < 0 || s >= n) { oob = 1; break; }
    }
    double elapsed = now_sec() - t0;
    CHECK(!oob, "连续一千万次落块无一次越界");

    unsigned long total = 0;
    for (int i = 0; i < n; i++) total += stripe_count(&t, i);
    CHECK(total == NPLACES, "一千万次落块全部计入条带表");

    double expect = (double)NPLACES / n;
    int dist_ok = 1;
    double max_dev = 0.0;
    for (int i = 0; i < n; i++) {
        double dev = (double)stripe_count(&t, i) / expect - 1.0;
        if (dev < 0) dev = -dev;
        if (dev > max_dev) max_dev = dev;
        if (dev > 0.20) dist_ok = 0;
    }
    printf("    分布最大偏差 %.4f%%（限值 20%%）\n", max_dev * 100.0);
    CHECK(dist_ok, "条带号分布偏差不超过两成");

    /* 判据 5：落一次不超过十五纳秒（按平均每次落块耗时衡量热路径）。 */
    double per_call_ns = elapsed / NPLACES * 1e9;
    printf("    平均每次落块 %.2f ns（限值 15 ns）\n", per_call_ns);
    CHECK(per_call_ns <= 15.0, "单次落块不超过 15 纳秒");

    /* 判据 8：条带数改动之后立刻生效。 */
    stripe_init(&t, 4);
    for (unsigned long blk = 0; blk < 100; blk++) stripe_place(&t, blk);
    CHECK(stripe_config(&t, 2) == 1, "热更新条带数 4->2 成功");
    CHECK(t.nstripes == 2, "改动后 nstripes 立刻为新值");
    int immediate_ok = 1;
    for (unsigned long blk = 0; blk < 1000; blk++) {
        int s = stripe_place(&t, blk);
        if (s < 0 || s >= 2) { immediate_ok = 0; break; }
    }
    /* 切换后旧的高位条带（2、3）已在新范围之外，计数必须恒为 0、永不增长。 */
    CHECK(immediate_ok && stripe_count(&t, 2) == 0 && stripe_count(&t, 3) == 0
          && (stripe_count(&t, 0) + stripe_count(&t, 1)) == 1000,
          "配置改动后新块立即按新条带数落位，旧条带不再增长");

    /* 非法热更新被拒绝，且保持原配置不变。 */
    int rejected = stripe_config(&t, 0) == 0 && stripe_config(&t, STRIPE_MAX + 1) == 0
                   && stripe_config(&t, -3) == 0 && t.nstripes == 2;
    CHECK(rejected, "非法条带数被拒绝且原配置不变");

    if (failures) { printf("stripe: %d CHECK(s) FAILED\n", failures); return 1; }
    printf("stripe: all checks passed\n");
    return 0;
}
