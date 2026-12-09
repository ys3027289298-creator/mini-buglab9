/*
 * txn_tiers.c —— 任务档位的全量密档扫描（-O2 构建，make tiers）。
 *
 * 事务数 N 从 1 到 10000 每一档都跑 tier_n_run（每档断言前四条）；
 * 键数 K 从 1 到 20000 每一档都跑 tier_k_run（每档断言前三条，
 * 并在 K 档内逐键核对写者数）。
 * 任一档失败立即打印档位与原因并以非零码退出。
 */
#include "txnengine.h"
#include "txn_tier_lib.h"

#include <stdio.h>
#include <stdint.h>
#include <time.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int main(void) {
    const uint32_t N_MAX = 10000u;
    const uint32_t K_MAX = 20000u;
    char err[512];

    printf("== txn_tiers: 全量密档 N=1..%u（前四条） K=1..%u（前三条） ==\n",
           N_MAX, K_MAX);

    uint64_t t0 = now_ns();
    uint64_t n_events = 0;
    for (uint32_t n = 1; n <= N_MAX; n++) {
        uint64_t ev = 0;
        int rc = tier_n_run(n, &ev, err, sizeof err);
        if (rc != 0) {
            printf("[TIER FAIL] N=%u: %s\n", n, err);
            return 1;
        }
        n_events += ev;
        if (n % 1000u == 0) {
            printf("  N 档位 %5u/%u 通过（累计事件 %llu，用时 %.2fs）\n",
                   n, N_MAX, (unsigned long long)n_events,
                   (now_ns() - t0) / 1e9);
            fflush(stdout);
        }
    }
    double n_sec = (now_ns() - t0) / 1e9;
    printf("N 档全部 %u 档通过，累计冲突事件 %llu，总用时 %.2fs\n",
           N_MAX, (unsigned long long)n_events, n_sec);

    uint64_t t1 = now_ns();
    uint64_t k_events = 0;
    for (uint32_t k = 1; k <= K_MAX; k++) {
        uint64_t ev = 0;
        int rc = tier_k_run(k, &ev, err, sizeof err);
        if (rc != 0) {
            printf("[TIER FAIL] K=%u: %s\n", k, err);
            return 1;
        }
        k_events += ev;
        if (k % 2000u == 0) {
            printf("  K 档位 %5u/%u 通过（累计事件 %llu，用时 %.2fs）\n",
                   k, K_MAX, (unsigned long long)k_events,
                   (now_ns() - t1) / 1e9);
            fflush(stdout);
        }
    }
    double k_sec = (now_ns() - t1) / 1e9;
    printf("K 档全部 %u 档通过，累计冲突事件 %llu，总用时 %.2fs\n",
           K_MAX, (unsigned long long)k_events, k_sec);

    printf("\nTIERS ALL GREEN: 事务数 1..%u 每档满足 R1-R4；"
           "键数 1..%u 每档满足 R1-R3。\n", N_MAX, K_MAX);
    return 0;
}
