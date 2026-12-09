#include <stdio.h>
#include "pagereclaim.h"

/* 原始故障的最小回归：ref>0 的页（1 和 3 档）不得被回收，ref==0 必须能回收。 */
static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); failures++; } \
} while (0)

int main(void) {
    pg_tab_t t;
    pgr_init(&t);

    int a = pgr_alloc(&t);
    CHECK(a >= 0, "pgr_alloc should return a page index");

    t.e[a].ref = 3;                 /* 模拟 3 个进程仍持有该页 */
    int got = pgr_reclaim(&t, 1);
    printf("pagereclaim: ref=3 reclaimed=%d used=%d (expect 0)\n", got, pgr_used(&t));
    CHECK(got == 0, "ref=3 page must not be reclaimed");
    CHECK(pgr_used(&t) == 1, "used count must stay 1");
    CHECK(t.e[a].used == 1 && t.e[a].ref == 3, "protected entry must stay untouched");

    t.e[a].ref = 1;                 /* 引用数为 1 同样受保护 */
    CHECK(pgr_reclaim(&t, 2) == 0, "ref=1 page must not be reclaimed");
    CHECK(pgr_used(&t) == 1, "used count must stay 1 for ref=1");

    /* 引用全部释放：ref==0 的页必须能被回收，且回收后状态清零 */
    t.e[a].ref = 0;
    got = pgr_reclaim(&t, 1);
    CHECK(got == 1, "ref=0 page must be reclaimable");
    CHECK(pgr_used(&t) == 0, "used count must become 0");
    CHECK(t.e[a].used == 0 && t.e[a].ref == 0 && t.e[a].accessed == 0,
          "reclaimed slot must be fully cleared");

    /* 回收后的槽位回到空闲池：分配游标从 hint 环形查找，先取游标前方空闲槽，
     * 绕回后原槽位 a 也必然能再次分配。 */
    int b = pgr_alloc(&t);
    CHECK(b >= 0 && b < PG, "cursor alloc returns a valid free slot");
    CHECK(t.e[b].used == 1 && t.e[b].ref == 1 && t.e[b].accessed == 1,
          "reallocated slot must have fresh state");
    CHECK(t.e[a].used == 0, "originally reclaimed slot is free");

    /* 配额边界：请求 0 / 负数不回收；请求数超过可回收数时只回收实际数量 */
    CHECK(pgr_reclaim(&t, 0) == 0, "n=0 reclaims nothing");
    CHECK(pgr_reclaim(&t, -5) == 0, "negative n reclaims nothing");
    t.e[b].ref = 0;
    CHECK(pgr_reclaim(&t, PG + 10) == 1, "over-quota request reclaims only available");
    CHECK(pgr_used(&t) == 0, "table empty after drain");

    /* 环形复用：空表再分配 PG 次，每个槽位恰好回来一次，最早回收的 a 也在其中 */
    int seen[PG] = {0};
    for (int k = 0; k < PG; k++) {
        int idx = pgr_alloc(&t);
        CHECK(idx >= 0, "wrap-around alloc succeeds while free slots exist");
        if (idx >= 0) {
            CHECK(idx >= 0 && idx < PG && !seen[idx], "each slot allocated at most once");
            seen[idx] = 1;
        }
    }
    for (int i = 0; i < PG; i++) CHECK(seen[i], "every page slot reusable after reclaim");
    CHECK(seen[a], "the first reclaimed page is reused after cursor wraps");
    CHECK(pgr_alloc(&t) == -1, "full table allocation returns -1");

    if (failures) {
        printf("pagereclaim regression: %d CHECK(S) FAILED\n", failures);
        return 1;
    }
    printf("pagereclaim regression: all checks passed\n");
    return 0;
}
