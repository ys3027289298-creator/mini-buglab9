/* 页回收容量档位验收：对 -DPG=<页数> 编译出的每一挡，验证验收前四条：
 *  1) ref>0 的页不被回收；2) ref==0 的页必能回收；
 *  3) 回收后槽位不再被访问（used/ref/accessed 清零）；4) 回收数不超过请求数。
 * 用法：pagereclaim_scale            （PG 由编译期 -DPG 决定，缺省 16）
 *       pagereclaim_scale --report   （额外打印一次全表回收耗时，不做 200ns 判定） */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "pagereclaim.h"

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("SCALE FAIL PG=%d: %s (%s:%d)\n", PG, msg, __FILE__, __LINE__); g_fail++; } \
} while (0)

static uint32_t rng_state = 0x51A7E1u ^ (uint32_t)PG;
static uint32_t rnd(void) {
    uint32_t x = rng_state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    rng_state = x;
    return x;
}
static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

int main(int argc, char **argv) {
    int report_only = argc > 1 && (strcmp(argv[1], "--report") == 0 || strcmp(argv[1], "-r") == 0);
    pg_tab_t *t = (pg_tab_t *)malloc(sizeof(pg_tab_t));
    if (!t) { printf("SCALE FATAL PG=%d: malloc failed\n", PG); return 2; }

    /* 场景 A：全部页在用且 ref>0（混合 1..5000），任何回收都必须返回 0 且原样保留 */
    pgr_init(t);
    for (int i = 0; i < PG; i++) CHECK(pgr_alloc(t) == i, "alloc all");
    for (int i = 0; i < PG; i++) t->e[i].ref = 1 + (int)(rnd() % 5000);
    int *ref_snap = (int *)malloc((size_t)PG * sizeof(int));
    CHECK(ref_snap != NULL, "snapshot alloc");
    for (int i = 0; i < PG; i++) ref_snap[i] = t->e[i].ref;

    int got = pgr_reclaim(t, PG);
    CHECK(got == 0, "all-ref>0 table: reclaim must return 0");
    CHECK(pgr_used(t) == PG, "all pages still used");
    for (int i = 0; i < PG; i++)
        CHECK(t->e[i].used == 1 && t->e[i].ref == ref_snap[i], "protected page unchanged");

    /* 场景 B：全部释放（ref=0，accessed 保持置位），一次大配额全部回收并清零 */
    pgr_init(t);
    for (int i = 0; i < PG; i++) { pgr_alloc(t); t->e[i].ref = 0; }
    double t0 = now_ns();
    got = pgr_reclaim(t, PG);
    double dt = now_ns() - t0;
    CHECK(got == PG, "all-ref=0 table: all pages reclaimed");
    CHECK(got <= PG, "reclaimed <= requested");
    CHECK(pgr_used(t) == 0, "used zero after full reclaim");
    for (int i = 0; i < PG; i++)
        CHECK(t->e[i].used == 0 && t->e[i].ref == 0 && t->e[i].accessed == 0,
              "every reclaimed slot quiescent");
    if (report_only)
        printf("SCALE PG=%d full-reclaim-one-call=%.1fns (%.3f ns/page)\n",
               PG, dt, dt / PG);

    /* 场景 C：混合布局 + 小配额截断，按扫描顺序独立计算期望集合 */
    pgr_init(t);
    for (int i = 0; i < PG; i++) { pgr_alloc(t); t->e[i].ref = 1 + (int)(rnd() % 1000); }
    int *reclaimable = (int *)malloc((size_t)PG * sizeof(int));
    CHECK(reclaimable != NULL, "candidate array alloc");
    int nr = 0;
    for (int i = 0; i < PG; i++)
        if ((i * 7 + 3) % 10 < 4) { t->e[i].ref = 0; reclaimable[nr++] = i; }

    int n = PG / 7 + 1;                 /* 小批次，可能截断 */
    if (n > PG) n = PG;
    int expect = n < nr ? n : nr;       /* 顺序扫描下前 expect 个候选被收 */
    got = pgr_reclaim(t, n);
    CHECK(got == expect, "mixed quota: count matches ordered expectation");
    CHECK(got <= n, "mixed quota: bound respected");
    for (int k = 0; k < expect; k++) {
        int i = reclaimable[k];
        CHECK(t->e[i].used == 0 && t->e[i].ref == 0 && t->e[i].accessed == 0,
              "expected candidate reclaimed and cleared");
    }
    for (int k = expect; k < nr; k++) {
        int i = reclaimable[k];
        CHECK(t->e[i].used == 1 && t->e[i].ref == 0, "quota-exhausted candidate remains");
    }
    for (int i = 0; i < PG; i++)
        if (t->e[i].ref > 0)
            CHECK(t->e[i].used == 1, "positive-ref page always stays used");

    /* 排空剩余候选 */
    got = pgr_reclaim(t, PG);
    CHECK(got == nr - expect, "drain reclaims exactly the remainder");
    CHECK(pgr_used(t) == PG - nr, "survivors are exactly positive-ref pages");

    /* 场景 D：0/负配额与超配额 */
    CHECK(pgr_reclaim(t, 0) == 0, "n=0");
    CHECK(pgr_reclaim(t, -1) == 0, "n<0");
    int before = pgr_used(t);
    got = pgr_reclaim(t, PG * 2);
    CHECK(got == 0 && pgr_used(t) == before, "no reclaimable left -> 0");

    free(ref_snap);
    free(reclaimable);
    free(t);
    if (g_fail) {
        printf("SCALE PG=%d: %d FAILURE(S)\n", PG, g_fail);
        return 1;
    }
    printf("SCALE PG=%d: criteria 1-4 PASS (pages=%d)\n", PG, PG);
    (void)report_only;
    return 0;
}
