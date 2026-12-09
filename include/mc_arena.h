/*
 * mc_arena.h — 可扩展的内存块竞技场与碎片整理引擎。
 *
 * 设计目标（对应验收条款）：
 *   1. 空闲总量足够但没有足够长的连续段时，普通首次适配会失败；
 *      整理（或 auto-compact）之后同样的申请成功。
 *   2. 整理后所有空闲块合并为一段连续空间（唯一 free extent）。
 *   3. 整理只搬迁已占用块的载荷并更新句柄地址，不改变占用集合、
 *      长度与载荷内容（FNV-1a64 校验）。
 *   4/8. 整理前后空闲块总量严格相等。
 *   5. 单块申请热路径为 O(1) 量级，release 基准均值 <= 80ns。
 *   6. 一万次申请的混合压测，托管策略（失败即整理重试）失败率 <= 10%。
 *   7. 块数 32 .. 1,000,000 逐档满足前四条。
 *
 * 该 API 与遗留的固定 32 块 mc_t（memcompact.h）共存，符号统一 mca_ 前缀。
 */
#ifndef MC_ARENA_H
#define MC_ARENA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MCA_ABI 1u
#define MCA_GATE_NS 80.0 /* 条款 5：单次申请延迟门限（纳秒） */

typedef struct mca_arena mca_arena_t;

/* 竞技场统计快照，字段顺序即 ctypes ABI，勿随意调整。 */
typedef struct mca_stats {
    uint32_t abi;                 /* MCA_ABI */
    uint32_t nblocks;             /* 总块数（32 .. 1,000,000） */
    uint32_t block_bytes;         /* 每块载荷字节数（0 = 仅记账） */
    uint32_t used_blocks;         /* 已占用块数 */
    uint32_t free_blocks;         /* 空闲块总数 */
    uint32_t largest_free_run;    /* 最大连续空闲段长度（块） */
    uint32_t free_hole_count;     /* 空闲段（碎片）数量 */
    double   fragmentation_rate;  /* 碎片率 = 1 - largest/free；free=0 时为 0 */
    uint64_t alloc_attempts;      /* 累计申请尝试 */
    uint64_t alloc_failures;      /* 累计申请失败（含整理后仍失败） */
    uint64_t compaction_count;    /* 累计整理次数 */
    uint64_t blocks_moved_total;  /* 累计搬迁块数 */
    int      auto_compact;        /* 失败时是否自动整理重试 */
} mca_stats_t;

/* 一次整理的完整报告，同时作为不变量证据。 */
typedef struct mca_compact_report {
    uint32_t abi;
    uint32_t nblocks;
    uint32_t used_blocks;
    uint32_t free_before;         /* 整理前空闲总量 */
    uint32_t free_after;          /* 整理后空闲总量（必须等于 free_before） */
    uint32_t largest_before;      /* 整理前最大连续空闲段 */
    uint32_t largest_after;       /* 整理后最大连续空闲段（应 == free_after） */
    uint32_t holes_before;        /* 整理前碎片数 */
    uint32_t holes_after;         /* 整理后碎片数（应为 1；无空闲时为 0） */
    uint32_t handles_total;        /* 存活句柄数 */
    uint32_t handles_relocated;    /* 实际改变地址的句柄数 */
    uint64_t moved_blocks;        /* 搬迁的块数 */
    uint64_t bytes_moved;         /* 搬迁的载荷字节数 */
    uint64_t duration_ns;         /* 整理耗时（CLOCK_MONOTONIC） */
    double   frag_before;         /* 整理前碎片率 */
    double   frag_after;         /* 整理后碎片率 */
    int      free_unchanged;     /* 条款 4/8：free_before == free_after */
    int      contiguous_after;   /* 条款 2：整理后空闲合成一段连续空间 */
    int      occupied_preserved;  /* 条款 3：占用集合与长度不变 */
    int      checksum_ok;         /* 所有带校验和的句柄载荷搬迁后一致 */
    int      ok;                  /* 以上全部成立 */
} mca_compact_report_t;

/* 创建 / 销毁竞技场。nblocks 任意正整数；block_bytes 为每块载荷大小。 */
mca_arena_t *mca_arena_new(uint32_t nblocks, uint32_t block_bytes);
void         mca_arena_delete(mca_arena_t *a);

/* 开启后，mca_alloc 因碎片找不到连续段时会自动整理并重试一次。 */
void         mca_arena_set_auto_compact(mca_arena_t *a, int enabled);

/* 申请 n 个连续块；成功返回句柄 id（从 1 开始），失败返回 0。
 * 若开启 auto-compact，碎片导致失败时自动整理并重试一次。 */
uint64_t     mca_alloc(mca_arena_t *a, uint32_t n);

/* 纯首次适配申请：不触发自动整理（用于复现/演示“整理前申请失败”）。 */
uint64_t     mca_alloc_raw(mca_arena_t *a, uint32_t n);

/* 释放句柄，相邻空闲段自动合并。成功返回 1，无效句柄返回 0。 */
int          mca_free(mca_arena_t *a, uint64_t id);

/* 拷贝占用位图（每块 1 字节，1=占用）到 out；返回 nblocks，参数非法 -1。 */
int          mca_used_bitmap(const mca_arena_t *a, unsigned char *out, uint32_t out_len);

/* 句柄元信息；任一输出指针可为 NULL。 */
int          mca_handle_info(const mca_arena_t *a, uint64_t id,
                              uint32_t *out_off, uint32_t *out_len,
                              uint64_t *out_checksum);

/* 句柄载荷起始指针（长度 = len * block_bytes）；无效 id 返回 NULL。 */
void        *mca_handle_data(mca_arena_t *a, uint64_t id);

/* 计算 / 读取句柄载荷的 FNV-1a64 校验和。 */
uint64_t     mca_handle_checksum(const mca_arena_t *a, uint64_t id);
int          mca_handle_store_checksum(mca_arena_t *a, uint64_t id);

/* 执行整理；rep 可为 NULL（自动整理内部调用时）。返回 0 表示流程完成。 */
int          mca_compact(mca_arena_t *a, mca_compact_report_t *rep);

/* 读取统计快照。 */
int          mca_stats(const mca_arena_t *a, mca_stats_t *st);

/* 全量不变量自检：空闲段有序/不重叠/求和一致、used 位图与句柄一致。
 * 出错时把首条错误写入 errbuf（至多 errlen-1 字节）；全部成立返回 0。 */
int          mca_verify(const mca_arena_t *a, char *errbuf, size_t errlen);

/* 工具函数。 */
uint64_t     mca_fnv1a64(const void *p, size_t n);
uint64_t     mca_now_ns(void);
const char  *mca_version(void);

#ifdef __cplusplus
}
#endif

#endif /* MC_ARENA_H */
