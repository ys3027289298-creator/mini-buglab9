/*
 * test_mc_scale.c — 条款 7：总块数从 32 改到 1,000,000，每一档都必须
 * 满足前四条（总量够则申请成功 / 整理合成连续空间 / 不改变已占用块 /
 * 总空闲不变）以及条款 8（整理前后空闲总量相等）。
 *
 * 每档使用同一确定性节拍布局（40% 空闲、洞长 1..4），并带载荷图案与
 * FNV 校验；N=1,000,000 时数据面仅 8 MiB、位图 1 MiB。
 */
#include <stdio.h>
#include <stdint.h>
#include "mc_arena.h"
#include "mc_test_util.h"

static int g_failures = 0;

static int run_tier(uint32_t N, uint32_t BB) {
    printf("-- tier N=%-8u block_bytes=%u --\n", N, BB);
    mca_arena_t *a = mca_arena_new(N, BB);
    if (!a) { printf("  [FAIL] create\n"); g_failures++; return 1; }

    mc_frag_plan_t p = mc_build_fragmented(a, N, BB, (uint64_t)N * 2654435761u);

    /* 布局自洽：请求大小超过最大洞、但不超过空闲总量。 */
    if (!(p.request > p.largest_hole && p.request <= p.free_blocks)) {
        printf("  [FAIL] plan inconsistent: req=%u largest=%u free=%u\n",
               p.request, p.largest_hole, p.free_blocks);
        g_failures++; mca_arena_delete(a); return 1;
    }

    /* 整理前：同一申请必须失败（证明该档确实存在碎片问题）。 */
    uint64_t pre = mca_alloc(a, p.request);
    if (pre != 0) {
        printf("  [FAIL] pre-compact alloc unexpectedly succeeded id=%llu\n",
               (unsigned long long)pre);
        g_failures++; mca_arena_delete(a); return 1;
    }

    mca_compact_report_t r;
    mca_compact(a, &r);

    int pattern_bad = mc_check_patterns(a, N, BB);
    char err[256] = {0};
    int verify_rc = mca_verify(a, err, sizeof(err));

    printf("  free=%-7u holes=%-4u largest=%-2u | compact free %u==%u %s | "
           "holes_after=%u largest_after=%u | moved=%-7llu reloc=%-5u ns=%-8llu | "
           "cksum=%d patterns_bad=%d verify=%s%s\n",
           p.free_blocks, p.hole_count, p.largest_hole,
           r.free_before, r.free_after, r.free_unchanged ? "OK" : "BAD",
           r.holes_after, r.largest_after,
           (unsigned long long)r.moved_blocks, r.handles_relocated,
           (unsigned long long)r.duration_ns,
           r.checksum_ok, pattern_bad,
           verify_rc == 0 ? "OK" : "FAIL", verify_rc == 0 ? "" : err);

    int ok = r.free_unchanged && r.contiguous_after && r.occupied_preserved &&
             r.checksum_ok && r.ok && pattern_bad == 0 && verify_rc == 0 &&
             r.free_after == p.free_blocks &&
             r.largest_after == r.free_after &&
             r.holes_after == (r.free_after ? 1u : 0u);

    /* 条款 1：整理后同一申请成功。 */
    uint64_t post = mca_alloc(a, p.request);
    if (post == 0) {
        printf("  [FAIL] post-compact alloc(%u) failed\n", p.request);
        g_failures++; ok = 0;
    }
    if (mca_verify(a, NULL, 0) != 0) {
        printf("  [FAIL] verify after post alloc\n"); g_failures++; ok = 0;
    }

    if (!ok) { g_failures++; printf("  [FAIL] tier N=%u violated invariants\n", N); }
    else printf("  [PASS] tier N=%u: criteria 1/2/3/4/8 hold\n", N);

    mca_arena_delete(a);
    return ok ? 0 : 1;
}

int main(void) {
    /* 从 32 到 1,000,000 的档位：包含题面点名的两端与常用倍增档。 */
    const uint32_t tiers[] = {
        32, 64, 128, 256, 512, 1024, 2048, 4096,
        65536, 131072, 262144, 524288, 1000000
    };
    const size_t nt = sizeof(tiers) / sizeof(tiers[0]);
    printf("== test_mc_scale: %zu tiers from %u to %u ==\n",
           nt, tiers[0], tiers[nt - 1]);

    for (size_t i = 0; i < nt; i++)
        run_tier(tiers[i], 8);

    if (g_failures) {
        printf("test_mc_scale: FAIL (%d tier/check failures)\n", g_failures);
        return 1;
    }
    printf("test_mc_scale: PASS — every tier 32..1,000,000 satisfies criteria 1,2,3,4,8\n");
    return 0;
}
