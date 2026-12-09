#ifndef FRAG_H
#define FRAG_H

#include <stddef.h>
#include <stdint.h>

/*
 * 可伸缩空闲块段（run）统计器。
 *
 * 块状态约定与 trim 组件一致：st[i] == 0 表示空闲，!= 0 表示已占用。
 * “段”指一段极大的连续空闲块（maximal contiguous free run）：
 *   - 连续的 8 个空闲块            -> 1 段；
 *   - 8 个互不相邻的空闲块          -> 8 段；
 *   - 段数恒 <= 空闲块数 <= 总块数。
 *
 * 段数 / 空闲量 / 最长段在每次回收、分配后增量维护，
 * frag_stats() / frag_segment_count() 为 O(1)，供 50ns 级统计路径使用；
 * frag_scan_*() / frag_runs() 是 O(N) 的暴力参考实现，用于校验增量结果。
 *
 * 设计规模：N 从 32 到 1,000,000 均为同一套实现。
 */

typedef struct frag_run {
    size_t start; /* 段首块下标 */
    size_t len;   /* 段内连续空闲块数 */
} frag_run_t;

typedef struct frag_stat {
    size_t blocks;          /* 总块数 N */
    size_t used_blocks;     /* 已占用块数 */
    size_t free_blocks;     /* 当前空闲块总数 */
    size_t segments;        /* 当前连续空闲段数（正确的合并口径） */
    size_t largest_run;     /* 最长连续空闲段长度 */
    uint64_t reclaim_calls;     /* 累计回收调用次数 */
    uint64_t reclaim_req_blocks;  /* 回收调用请求的块数之和（标记量） */
    uint64_t new_free_total;     /* 其中真正由占用转为空闲的块数 */
} frag_stat_t;

typedef struct frag_grid frag_grid_t;

/* 创建 N 块的统计器；初始全部占用（与“先写入再回收”的服务端路径一致）。
 * N == 0 或分配失败返回 NULL。 */
frag_grid_t *frag_new(size_t blocks);

/* 释放统计器及其块状态数组。 */
void frag_destroy(frag_grid_t *g);

/* 重置整块状态：all_free 非 0 时全部空闲（整盘一个大段），否则全部占用。
 * 同时清零累计计数。 */
void frag_reset(frag_grid_t *g, int all_free);

/* 回收区间 [from, from+len)：把其中的块标记为空闲（空间回收主入口）。
 * 返回本次真正新释放（占用 -> 空闲）的块数；
 * 参数越界（含 len==0）返回 (size_t)-1。
 * 重复回收已空闲的块是合法的：不会重复计入空闲总量，也不会虚增段数。 */
size_t frag_reclaim(frag_grid_t *g, size_t from, size_t len);

/* 把区间 [from, from+len) 直接置为占用（写入路径分配后登记）。
 * 成功返回 1，越界返回 0。 */
int frag_set_used(frag_grid_t *g, size_t from, size_t len);

/* first-fit 分配连续 len 块并标记为占用；成功返回起始下标，无足够连续空间返回 (size_t)-1。 */
size_t frag_alloc_contig(frag_grid_t *g, size_t len);

/* ---- O(1) 统计访问器（热路径，单次统计目标 <= 50ns） ---- */
frag_stat_t frag_stats(const frag_grid_t *g);
size_t        frag_blocks(const frag_grid_t *g);
size_t        frag_free_blocks(const frag_grid_t *g);
size_t        frag_segment_count(const frag_grid_t *g);
size_t        frag_largest_run(const frag_grid_t *g);
uint64_t      frag_reclaim_calls(const frag_grid_t *g);

/* 碎片率（段密度口径）= segments / blocks，取值 [0,1]。
 * 该口径下：按块误报时段数==空闲块数，九成空闲即报九成；
 * 正确合并后段数约为块数一成时，碎片率即一成。
 * 无块（不应出现）返回 0。 */
double frag_fragmentation_rate(const frag_grid_t *g);

/* 段均空闲率口径 = segments / free_blocks：
 * 8 个连续块 -> 1/8 = 0.125；8 个分散块 -> 8/8 = 1.0。无空闲返回 0。 */
double frag_run_density(const frag_grid_t *g);

/* ---- O(N) 暴力参考实现（校验 / 枚举 / 测试预言） ---- */
size_t frag_scan_free(const frag_grid_t *g);
size_t frag_scan_segments(const frag_grid_t *g);
size_t frag_scan_largest(const frag_grid_t *g);

/* 枚举全部段到 out[0..cap)；返回实际段总数（可能大于 cap，此时仅填前 cap 个）。 */
size_t frag_runs(const frag_grid_t *g, frag_run_t *out, size_t cap);

/* 第 i 块当前是否空闲：1 空闲 / 0 占用 / 越界 -1。 */
int frag_is_free(const frag_grid_t *g, size_t i);

#endif /* FRAG_H */
