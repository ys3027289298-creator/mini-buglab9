#include "frag.h"

#include <stdlib.h>
#include <string.h>

/*
 * 实现要点：
 *
 * 段数的增量维护采用“受影响窗口局部重算”。一次区间状态变更只可能改变
 * 与 [from, from+len) 相交或与其两端相邻的段，因此取窗口
 *   W = [max(0, from-1), min(n, from+len+1))
 * 变更前用同一把扫描口径算出窗口内段数 old_local，变更后算出 new_local，
 * 全局段数修正为 segments += new_local - old_local（分步加减避免无符号回绕）。
 * 窗口边缘把被截断的长段仍计为一个段，变更前后口径一致，差值精确。
 *
 * 空闲块数按真正的状态翻转计数，重复回收不会重复记账，
 * 因此 free_blocks 始终等于逐块扫描的空闲总量（验收第 4 条）。
 */

struct frag_grid {
    unsigned char *st; /* 0 = 空闲，非 0 = 占用 */
    size_t n;
    size_t free_blocks;
    size_t segments;
    size_t largest_run;
    uint64_t reclaim_calls;
    uint64_t reclaim_req_blocks;
    uint64_t new_free_total;
};

/* 统计半开窗口 [a,b) 内的极大连续空闲段数。
 * 扫描时 prev_free 初值为 0：若 a 处空闲，即使该段在窗口左侧已开始，
 * 也在窗口内计为一个段（与全局段一一对应，见文件头说明）。 */
static size_t window_segments(const unsigned char *st, size_t a, size_t b)
{
    size_t runs = 0;
    int prev_free = 0;
    for (size_t i = a; i < b; i++) {
        int cur_free = (st[i] == 0);
        if (cur_free && !prev_free)
            runs++;
        prev_free = cur_free;
    }
    return runs;
}

frag_grid_t *frag_new(size_t blocks)
{
    if (blocks == 0)
        return NULL;
    frag_grid_t *g = (frag_grid_t *)calloc(1, sizeof(*g));
    if (!g)
        return NULL;
    g->st = (unsigned char *)malloc(blocks);
    if (!g->st) {
        free(g);
        return NULL;
    }
    g->n = blocks;
    frag_reset(g, 0); /* 初始全部占用 */
    return g;
}

void frag_destroy(frag_grid_t *g)
{
    if (!g)
        return;
    free(g->st);
    free(g);
}

void frag_reset(frag_grid_t *g, int all_free)
{
    if (!g)
        return;
    memset(g->st, all_free ? 0 : 1, g->n);
    g->free_blocks = all_free ? g->n : 0;
    g->segments = all_free ? 1 : 0; /* n > 0（frag_new 拒绝 0） */
    g->largest_run = all_free ? g->n : 0;
    g->reclaim_calls = 0;
    g->reclaim_req_blocks = 0;
    g->new_free_total = 0;
}

/* 通用区间状态置位：set_free=1 置空闲（回收），set_free=0 置占用（分配登记）。
 * 返回真正发生翻转的块数（回收路径即新释放块数）；越界返回 (size_t)-1。 */
static size_t set_range(frag_grid_t *g, size_t from, size_t len, int set_free)
{
    if (!g || len == 0 || from > g->n || len > g->n - from)
        return (size_t)-1;

    const size_t l = from;
    const size_t r = from + len; /* 半开右端 */
    const size_t a = (l > 0) ? l - 1 : 0;
    const size_t b = (r < g->n) ? r + 1 : g->n;

    const size_t old_local = window_segments(g->st, a, b);

    size_t flipped = 0;
    size_t free_delta = 0;
    for (size_t i = l; i < r; i++) {
        int is_free = (g->st[i] == 0);
        int want_free = set_free ? 1 : 0;
        if (is_free != want_free) {
            g->st[i] = (unsigned char)(want_free ? 0 : 1);
            flipped++;
            free_delta += want_free ? 1 : (size_t)-1;
        }
    }

    const size_t new_local = window_segments(g->st, a, b);

    /* 先加后减，避免 size_t 无符号回绕；数学上结果即全局段数修正。 */
    g->segments += new_local;
    g->segments -= old_local;
    g->free_blocks += free_delta;

    if (set_free) {
        /* 回收只会合并/新生段，最长段单调不减：从变更区间向两侧扩张，
         * 求出合并后整段的真实长度并更新最大值。 */
        size_t p = l;
        while (p > 0 && g->st[p - 1] == 0)
            p--;
        size_t q = r;
        while (q < g->n && g->st[q] == 0)
            q++;
        size_t merged = q - p;
        if (merged > g->largest_run)
            g->largest_run = merged;

        g->reclaim_calls++;
        g->reclaim_req_blocks += (uint64_t)len;
        g->new_free_total += (uint64_t)flipped;
    } else {
        /* 分配可能把一个长段切短，最长段可能变小，做一次 O(N) 重算。
         * 分配不在 50ns 统计热路径上（统计走缓存计数器）。 */
        g->largest_run = frag_scan_largest(g);
    }
    return flipped;
}

size_t frag_reclaim(frag_grid_t *g, size_t from, size_t len)
{
    return set_range(g, from, len, 1);
}

int frag_set_used(frag_grid_t *g, size_t from, size_t len)
{
    return set_range(g, from, len, 0) != (size_t)-1;
}

size_t frag_alloc_contig(frag_grid_t *g, size_t len)
{
    if (!g || len == 0 || len > g->n)
        return (size_t)-1;

    size_t i = 0;
    while (i < g->n) {
        if (g->st[i] != 0) {
            i++;
            continue;
        }
        size_t s = i;
        while (i < g->n && g->st[i] == 0)
            i++;
        size_t run_len = i - s;
        if (run_len >= len) {
            /* 在段首分配 len 块，剩余部分仍是同一段空闲块（窗口增量会计数正确）。 */
            if (set_range(g, s, len, 0) == (size_t)-1)
                return (size_t)-1;
            return s;
        }
    }
    return (size_t)-1;
}

frag_stat_t frag_stats(const frag_grid_t *g)
{
    frag_stat_t s;
    memset(&s, 0, sizeof(s));
    if (!g)
        return s;
    s.blocks = g->n;
    s.free_blocks = g->free_blocks;
    s.used_blocks = g->n - g->free_blocks;
    s.segments = g->segments;
    s.largest_run = g->largest_run;
    s.reclaim_calls = g->reclaim_calls;
    s.reclaim_req_blocks = g->reclaim_req_blocks;
    s.new_free_total = g->new_free_total;
    return s;
}

size_t frag_blocks(const frag_grid_t *g) { return g ? g->n : 0; }
size_t frag_free_blocks(const frag_grid_t *g) { return g ? g->free_blocks : 0; }
size_t frag_segment_count(const frag_grid_t *g) { return g ? g->segments : 0; }
size_t frag_largest_run(const frag_grid_t *g) { return g ? g->largest_run : 0; }
uint64_t frag_reclaim_calls(const frag_grid_t *g) { return g ? g->reclaim_calls : 0; }

double frag_fragmentation_rate(const frag_grid_t *g)
{
    if (!g || g->n == 0)
        return 0.0;
    return (double)g->segments / (double)g->n;
}

double frag_run_density(const frag_grid_t *g)
{
    if (!g || g->free_blocks == 0)
        return 0.0;
    return (double)g->segments / (double)g->free_blocks;
}

size_t frag_scan_free(const frag_grid_t *g)
{
    if (!g)
        return 0;
    size_t n = 0;
    for (size_t i = 0; i < g->n; i++)
        if (g->st[i] == 0)
            n++;
    return n;
}

size_t frag_scan_segments(const frag_grid_t *g)
{
    if (!g)
        return 0;
    return window_segments(g->st, 0, g->n);
}

size_t frag_scan_largest(const frag_grid_t *g)
{
    if (!g)
        return 0;
    size_t best = 0, cur = 0;
    for (size_t i = 0; i < g->n; i++) {
        if (g->st[i] == 0) {
            cur++;
            if (cur > best)
                best = cur;
        } else {
            cur = 0;
        }
    }
    return best;
}

size_t frag_runs(const frag_grid_t *g, frag_run_t *out, size_t cap)
{
    if (!g)
        return 0;
    size_t total = 0;
    size_t i = 0;
    while (i < g->n) {
        if (g->st[i] != 0) {
            i++;
            continue;
        }
        size_t start = i;
        while (i < g->n && g->st[i] == 0)
            i++;
        size_t len = i - start;
        if (out && total < cap) {
            out[total].start = start;
            out[total].len = len;
        }
        total++;
    }
    return total;
}

int frag_is_free(const frag_grid_t *g, size_t i)
{
    if (!g || i >= g->n)
        return -1;
    return g->st[i] == 0 ? 1 : 0;
}
