/*
 * mc_test_util.h — 验收测试共用的确定性碎片布局构造与校验工具。
 * 仅被 tests/test_*.c 包含；static inline 不产生跨 TU 符号。
 */
#ifndef MC_TEST_UTIL_H
#define MC_TEST_UTIL_H

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "mc_arena.h"

/* 确定性 xorshift64 PRNG（压测负载用）。 */
typedef struct { uint64_t s; } mc_rng_t;
static inline uint64_t mc_rng_next(mc_rng_t *r) {
    uint64_t x = r->s ? r->s : 0x9e3779b97f4a7c15ULL;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    r->s = x;
    return x;
}
static inline uint32_t mc_rng_range(mc_rng_t *r, uint32_t hi) { /* [0,hi) */
    return (uint32_t)(mc_rng_next(r) % hi);
}

typedef struct {
    uint32_t nblocks;
    uint32_t free_blocks;     /* 空闲总量（约 N 的 40%） */
    uint32_t hole_count;      /* 碎片（空闲段）数量，N=512 时约几十处 */
    uint32_t largest_hole;    /* 最大连续洞长度（<=4） */
    uint32_t request;         /* largest_hole + 1：总量够但无段可容纳 */
} mc_frag_plan_t;

/*
 * 构造“整盘先占满、再按固定节拍挖洞”的布局：
 *   每个节拍 = 长度 hl∈[1,4] 的洞 + 长度 ul∈[2,6] 的占用间隔；
 * 初始 N 个单块申请是稠密的（id == 块号+1），所以按 id 连续释放
 * 即得到长度 hl 的连续洞，且洞间至少隔 2 个占用块、不会合并。
 * 每个存活句柄写入按 id 派生的字节图案并登记 FNV 校验和。
 */
static inline mc_frag_plan_t mc_build_fragmented(mca_arena_t *a, uint32_t N,
                                                 uint32_t bb, uint64_t seed) {
    (void)seed;
    for (uint32_t b = 0; b < N; b++) {
        uint64_t id = mca_alloc(a, 1);
        if (id == 0) { fprintf(stderr, "mc_test_util: full alloc at %u failed\n", b); exit(2); }
        if (bb) {
            unsigned char *p = (unsigned char *)mca_handle_data(a, id);
            if (!p) { fprintf(stderr, "mc_test_util: no data plane\n"); exit(2); }
            for (uint32_t k = 0; k < bb; k++)
                p[k] = (unsigned char)((id * 31u + k * 7u + 1u) & 0xffu);
            if (mca_handle_store_checksum(a, id) != 0) { fprintf(stderr, "checksum fail\n"); exit(2); }
        }
    }

    mc_frag_plan_t plan;
    memset(&plan, 0, sizeof(plan));
    plan.nblocks = N;

    uint32_t pos = 0, seg = 0;
    while (pos < N) {
        uint32_t hl = 1 + (seg * 7u) % 4u;   /* 1..4 */
        uint32_t ul = 2 + (seg * 13u) % 5u;  /* 2..6 */
        if (hl > N - pos) hl = N - pos;

        for (uint32_t j = 0; j < hl; j++) {
            if (mca_free(a, (uint64_t)(pos + j + 1)) != 1) {
                fprintf(stderr, "mc_test_util: free id %llu failed\n",
                        (unsigned long long)(pos + j + 1));
                exit(2);
            }
        }
        plan.free_blocks += hl;
        plan.hole_count++;
        if (hl > plan.largest_hole) plan.largest_hole = hl;
        pos += hl;

        if (pos >= N) break;
        uint32_t use = ul < N - pos ? ul : N - pos;
        pos += use; /* 间隔中的句柄保持存活 */
        seg++;
    }
    plan.request = plan.largest_hole + 1;
    return plan;
}

/*
 * 独立逐字节复核 id 1..max_id 中所有存活句柄的载荷图案。
 * 返回不一致的句柄数（0 表示全部完好）。
 */
static inline int mc_check_patterns(mca_arena_t *a, uint32_t max_id, uint32_t bb) {
    int bad = 0;
    for (uint32_t id = 1; id <= max_id; id++) {
        uint32_t off = 0, len = 0;
        if (mca_handle_info(a, (uint64_t)id, &off, &len, NULL) != 0) continue; /* 已释放 */
        unsigned char *p = (unsigned char *)mca_handle_data(a, (uint64_t)id);
        if (!p || len != 1) { bad++; continue; }
        for (uint32_t k = 0; k < bb; k++) {
            unsigned char expect = (unsigned char)((id * 31u + k * 7u + 1u) & 0xffu);
            if (p[k] != expect) {
                fprintf(stderr, "pattern mismatch id=%u k=%u got=%02x expect=%02x\n",
                        id, k, p[k], expect);
                bad++;
                break;
            }
        }
    }
    return bad;
}

#endif /* MC_TEST_UTIL_H */
