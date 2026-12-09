/*
 * consread 单档位规模测试：由 run_consread_accept.sh 按档 -DCR_VMAX= / -DCR_KMAX=
 * 逐档编译运行，对应任务书标准 6（版本号档位）与标准 7（键数档位）。
 * 不传宏时用温和默认值，保证 Makefile 的 make all / make run 直接可跑。
 *
 *   CR_VMAX=N : 单键写版本 1..N，全量核对前三条（每版取值、缺失 N+1、三版本小键）
 *   CR_KMAX=K : K 个键各写 1..3 版，全量核对前两条（每键每版、缺失版本/键）
 * 两个宏可同时给出。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>

#include "consread.h"
#include "cr_test_util.h"

#ifndef CR_VMAX
#define CR_VMAX 1000
#endif
#ifndef CR_KMAX
#define CR_KMAX 100
#endif

static void run_v_tier(unsigned n) {
    printf("scale V tier: versions 1..%u\n", n);
    crtab_t t;
    cr_init(&t);
    for (unsigned v = 1; v <= n; v++)
        CR_CHECK(cr_put(&t, 1, cr_model_ver(v), v) == 1, "v-tier put");
    long bad = 0;
    for (unsigned v = 1; v <= n; v++) {
        int got = 0;
        if (cr_get(&t, 1, v, &got) != 1 || got != cr_model_ver(v)) bad++;
    }
    int x = 0;
    int miss = cr_get(&t, 1, n + 1, &x);
    CR_CHECK(bad == 0, "v-tier: every version reads its history value");
    CR_CHECK(miss == 0, "v-tier: version n+1 does not exist");

    CR_CHECK(cr_put(&t, 2, 11, 1) && cr_put(&t, 2, 22, 2) && cr_put(&t, 2, 33, 3),
             "v-tier: three-write key");
    int e3[3] = {11, 22, 33};
    for (unsigned v = 1; v <= 3; v++) {
        int got = 0;
        CR_CHECK(cr_get(&t, 2, v, &got) == 1 && got == e3[v - 1],
                 "v-tier: three versions each own value");
    }
    cr_stats_t st;
    cr_stats(&t, &st);
    printf("  v-tier n=%u bad=%ld miss=%d versions=%llu dense=%llu sparse=%llu\n",
           n, bad, miss, (unsigned long long)st.versions,
           (unsigned long long)st.dense_keys, (unsigned long long)st.sparse_keys);
    cr_destroy(&t);
}

static void run_k_tier(int kmax) {
    printf("scale K tier: keys 1..%d (3 versions each)\n", kmax);
    crtab_t t;
    cr_init(&t);
    for (int k = 1; k <= kmax; k++)
        for (unsigned v = 1; v <= 3; v++)
            CR_CHECK(cr_put(&t, k, k * 100 + (int)v, v) == 1, "k-tier put");
    long bad = 0;
    for (int k = 1; k <= kmax; k++) {
        for (unsigned v = 1; v <= 3; v++) {
            int got = 0;
            if (cr_get(&t, k, v, &got) != 1 || got != k * 100 + (int)v) bad++;
        }
        int x = 0;
        if (cr_get(&t, k, 9, &x) != 0) bad++;
        if (cr_get(&t, k + 1000000, 1, &x) != 0) bad++;
    }
    CR_CHECK(bad == 0, "k-tier: every key/version correct and missing reads miss");
    cr_stats_t st;
    cr_stats(&t, &st);
    printf("  k-tier k=%d bad=%ld keys=%llu versions=%llu\n", kmax, bad,
           (unsigned long long)st.keys, (unsigned long long)st.versions);
    cr_destroy(&t);
}

int main(void) {
    run_v_tier((unsigned)CR_VMAX);
    run_k_tier((int)CR_KMAX);
    return cr_report_summary("test_consread_scale");
}
