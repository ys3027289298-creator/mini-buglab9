/*
 * mc_arena.c — 碎片整理引擎实现（见 mc_arena.h 的条款映射）。
 *
 * 关键结构：
 *   - used[]：每块 1 字节的占用位图（N=1e6 时仅 1 MiB，扫描/重建快）。
 *   - data  ：N * block_bytes 的载荷区；整理用 memmove 前向搬移（w <= src）。
 *   - 空闲段：索引双向链表（节点在动态池中，索引稳定，池扩容不影响链表）；
 *     另用 ext_start/ext_end 边界映射，释放时 O(1) 定位左右邻段并合并，
 *     表头 O(1) 插入，支撑 1,000,000 块的构造与 churn 负载。
 *   - 句柄表：append-only，id 从 1 开始且等于槽位号；整理后更新 offset。
 */
#include "mc_arena.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

#define MCA_EXT_NONE ((int32_t)-1)

typedef struct mca_extent {
    uint32_t off;
    uint32_t len;
    int32_t  prev;
    int32_t  next;
} mca_extent_t;

typedef struct mca_handle {
    uint64_t id;
    uint32_t off;
    uint32_t len;
    uint64_t checksum;
    int      alive;
} mca_handle_t;

struct mca_arena {
    uint32_t nblocks;
    uint32_t block_bytes;
    unsigned char *used;
    unsigned char *data;

    mca_extent_t *ext;          /* 空闲段节点池（索引稳定，扩容不失效） */
    size_t        ext_cap;
    size_t        ext_n;        /* 池中已分配节点数 */
    int32_t       ext_head;     /* 空闲段双向链表头（无序，表头 O(1) 插入） */
    int32_t       ext_dead;     /* 可复用节点栈 */
    /* 边界映射：ext_start[off] = 起点恰为 off 的空闲段节点；
     * ext_end[end] = 排他终点恰为 end 的空闲段节点（end 可取 N）。
     * 释放时据此 O(1) 找到左右邻段并合并，避免线性扫描整条链表。 */
    int32_t      *ext_start;
    int32_t      *ext_end;

    mca_handle_t *h;            /* 句柄表，槽位 id-1 */
    size_t        h_cap;
    size_t        h_n;

    uint32_t used_count;
    int      auto_compact;

    uint64_t alloc_attempts;
    uint64_t alloc_failures;
    uint64_t compaction_count;
    uint64_t blocks_moved_total;
};

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

uint64_t mca_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

const char *mca_version(void) { return "mc_arena 1.0 (ABI 1)"; }

uint64_t mca_fnv1a64(const void *p, size_t n) {
    const unsigned char *b = (const unsigned char *)p;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "mca: out of memory (%zu bytes)\n", n); abort(); }
    return p;
}

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { fprintf(stderr, "mca: out of memory (%zu bytes)\n", n); abort(); }
    return q;
}

/* ------------------------------------------------------------------ */
/* 空闲段索引链表 + 边界映射（O(1) 邻接合并）                          */
/* ------------------------------------------------------------------ */

static void ext_unlink(mca_arena_t *a, int32_t idx);

static void ext_map_set(mca_arena_t *a, int32_t idx) {
    const mca_extent_t *e = &a->ext[idx];
    a->ext_start[e->off] = idx;
    a->ext_end[(uint64_t)e->off + e->len] = idx; /* end <= nblocks */
}

static void ext_map_clear(mca_arena_t *a, int32_t idx) {
    const mca_extent_t *e = &a->ext[idx];
    if (a->ext_start[e->off] == idx) a->ext_start[e->off] = MCA_EXT_NONE;
    uint32_t end = e->off + e->len;
    if (a->ext_end[end] == idx) a->ext_end[end] = MCA_EXT_NONE;
}

static void ext_maps_reset(mca_arena_t *a) {
    memset(a->ext_start, 0xff, sizeof(int32_t) * a->nblocks);
    memset(a->ext_end, 0xff, sizeof(int32_t) * (a->nblocks + 1));
}

static int32_t ext_new(mca_arena_t *a, uint32_t off, uint32_t len) {
    int32_t idx;
    if (a->ext_dead != MCA_EXT_NONE) {
        idx = a->ext_dead;
        a->ext_dead = a->ext[idx].next;
    } else {
        if (a->ext_n == a->ext_cap) {
            a->ext_cap = a->ext_cap ? a->ext_cap * 2 : 16;
            a->ext = (mca_extent_t *)xrealloc(a->ext, a->ext_cap * sizeof(mca_extent_t));
        }
        idx = (int32_t)a->ext_n++;
    }
    a->ext[idx].off = off;
    a->ext[idx].len = len;
    a->ext[idx].prev = MCA_EXT_NONE;
    a->ext[idx].next = MCA_EXT_NONE;
    ext_map_set(a, idx);
    return idx;
}

/* 把节点压入可复用栈（不改动映射、不脱链；用于整表重建）。 */
static void ext_push_dead(mca_arena_t *a, int32_t idx) {
    a->ext[idx].next = a->ext_dead;
    a->ext[idx].prev = MCA_EXT_NONE;
    a->ext_dead = idx;
}

/* 脱链 + 清映射 + 回收节点。 */
static void ext_remove(mca_arena_t *a, int32_t idx) {
    ext_unlink(a, idx);
    ext_map_clear(a, idx);
    ext_push_dead(a, idx);
}

/* 表头插入（O(1)）；链表不保证按偏移有序，分配时全表首次适配仍正确。 */
static void ext_link_head(mca_arena_t *a, int32_t idx) {
    a->ext[idx].prev = MCA_EXT_NONE;
    a->ext[idx].next = a->ext_head;
    if (a->ext_head != MCA_EXT_NONE) a->ext[a->ext_head].prev = idx;
    a->ext_head = idx;
}

static void ext_unlink(mca_arena_t *a, int32_t idx) {
    int32_t p = a->ext[idx].prev;
    int32_t n = a->ext[idx].next;
    if (p == MCA_EXT_NONE) a->ext_head = n;
    else a->ext[p].next = n;
    if (n != MCA_EXT_NONE) a->ext[n].prev = p;
    a->ext[idx].prev = a->ext[idx].next = MCA_EXT_NONE;
}

/* 遍历统计：返回空闲总量、最大段长、段数。 */
static void ext_scan(const mca_arena_t *a, uint32_t *free_total,
                     uint32_t *largest, uint32_t *holes) {
    uint32_t total = 0, maxlen = 0, count = 0;
    for (int32_t i = a->ext_head; i != MCA_EXT_NONE; i = a->ext[i].next) {
        total += a->ext[i].len;
        if (a->ext[i].len > maxlen) maxlen = a->ext[i].len;
        count++;
    }
    if (free_total) *free_total = total;
    if (largest) *largest = maxlen;
    if (holes) *holes = count;
}

/* ------------------------------------------------------------------ */
/* 竞技场生命周期                                                      */
/* ------------------------------------------------------------------ */

mca_arena_t *mca_arena_new(uint32_t nblocks, uint32_t block_bytes) {
    if (nblocks == 0) return NULL;
    mca_arena_t *a = (mca_arena_t *)xmalloc(sizeof(*a));
    memset(a, 0, sizeof(*a));
    a->nblocks = nblocks;
    a->block_bytes = block_bytes;
    a->used = (unsigned char *)xmalloc((size_t)nblocks);
    memset(a->used, 0, nblocks);
    if (block_bytes) {
        a->data = (unsigned char *)xmalloc((size_t)nblocks * block_bytes);
        memset(a->data, 0, (size_t)nblocks * block_bytes);
    }
    a->ext_cap = 16;
    a->ext = (mca_extent_t *)xmalloc(a->ext_cap * sizeof(mca_extent_t));
    a->ext_n = 0;
    a->ext_dead = MCA_EXT_NONE;
    a->ext_start = (int32_t *)xmalloc((size_t)nblocks * sizeof(int32_t));
    a->ext_end = (int32_t *)xmalloc((size_t)(nblocks + 1) * sizeof(int32_t));
    ext_maps_reset(a);
    a->ext_head = ext_new(a, 0, nblocks); /* 唯一初始空闲段（写入边界映射） */
    a->h_cap = 64;
    a->h = (mca_handle_t *)xmalloc(a->h_cap * sizeof(mca_handle_t));
    return a;
}

void mca_arena_delete(mca_arena_t *a) {
    if (!a) return;
    free(a->used);
    free(a->data);
    free(a->ext);
    free(a->ext_start);
    free(a->ext_end);
    free(a->h);
    free(a);
}

void mca_arena_set_auto_compact(mca_arena_t *a, int enabled) {
    if (a) a->auto_compact = enabled ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* 分配 / 释放                                                         */
/* ------------------------------------------------------------------ */

static uint64_t handle_append(mca_arena_t *a, uint32_t off, uint32_t len) {
    if (a->h_n == a->h_cap) {
        a->h_cap *= 2;
        a->h = (mca_handle_t *)xrealloc(a->h, a->h_cap * sizeof(mca_handle_t));
    }
    uint64_t id = (uint64_t)a->h_n + 1;
    mca_handle_t *hd = &a->h[a->h_n++];
    hd->id = id;
    hd->off = off;
    hd->len = len;
    hd->checksum = 0;
    hd->alive = 1;
    return id;
}

/* 首次适配：遍历空闲段链表找第一个 len >= n 的段，从段首切出。
 * 链表不保证偏移有序，但“第一个可容纳段”始终是合法分配。 */
static uint64_t alloc_first_fit(mca_arena_t *a, uint32_t n) {
    for (int32_t i = a->ext_head; i != MCA_EXT_NONE; i = a->ext[i].next) {
        mca_extent_t *e = &a->ext[i];
        if (e->len < n) continue;

        uint32_t off = e->off;
        memset(a->used + off, 1, n);
        a->used_count += n;

        if (e->len == n) {
            ext_remove(a, i);
        } else {
            /* 从段首切出：排他终点不变，仅起点后移，更新 start 映射。 */
            uint32_t old_off = e->off;
            e->off += n;
            e->len -= n;
            a->ext_start[old_off] = MCA_EXT_NONE;
            a->ext_start[e->off] = i;
        }
        return handle_append(a, off, n);
    }
    return 0;
}

uint64_t mca_alloc_raw(mca_arena_t *a, uint32_t n) {
    if (!a || n == 0) return 0;
    a->alloc_attempts++;

    /* 总量快速拒绝：空闲总和都不够，整理也无济于事。 */
    if ((uint64_t)n > (uint64_t)a->nblocks - a->used_count) {
        a->alloc_failures++;
        return 0;
    }

    uint64_t id = alloc_first_fit(a, n);
    if (!id) a->alloc_failures++;
    return id;
}

uint64_t mca_alloc(mca_arena_t *a, uint32_t n) {
    if (!a || n == 0) return 0;
    if (!a->auto_compact) return mca_alloc_raw(a, n);

    /* 托管策略：先尝试普通首次适配；碎片导致失败时整理后重试一次。 */
    uint64_t id = mca_alloc_raw(a, n);
    if (id) return id;
    mca_compact(a, NULL);
    return mca_alloc_raw(a, n);
}

int mca_used_bitmap(const mca_arena_t *a, unsigned char *out, uint32_t out_len) {
    if (!a || !out || out_len < a->nblocks) return -1;
    memcpy(out, a->used, a->nblocks);
    return (int)a->nblocks;
}

int mca_free(mca_arena_t *a, uint64_t id) {
    if (!a || id == 0 || id > a->h_n) return 0;
    mca_handle_t *hd = &a->h[id - 1];
    if (!hd->alive) return 0;

    uint32_t off = hd->off;
    uint32_t len = hd->len;
    memset(a->used + off, 0, len);
    a->used_count -= len;
    hd->alive = 0;

    /* 边界映射 O(1) 找左右相邻空闲段（映射始终与链表几何同步）。 */
    int32_t L = (off > 0) ? a->ext_end[off] : MCA_EXT_NONE;
    int32_t R = ((uint64_t)off + len < a->nblocks) ? a->ext_start[off + len]
                                                   : MCA_EXT_NONE;

    if (L != MCA_EXT_NONE && R != MCA_EXT_NONE) {
        mca_extent_t *le = &a->ext[L], *re = &a->ext[R];
        uint32_t new_end = re->off + re->len;
        ext_map_clear(a, R);                 /* 清 R 的 start/end 映射 */
        ext_unlink(a, R);
        ext_push_dead(a, R);                 /* R 节点回收复用 */
        a->ext_end[off] = MCA_EXT_NONE;      /* L 旧终点键 off 作废 */
        le->len = new_end - le->off;
        a->ext_end[new_end] = L;             /* 合并段的新终点；L 的起点不变 */
    } else if (L != MCA_EXT_NONE) {
        mca_extent_t *le = &a->ext[L];
        uint32_t new_end = off + len;
        a->ext_end[off] = MCA_EXT_NONE;
        le->len += len;
        a->ext_end[new_end] = L;
    } else if (R != MCA_EXT_NONE) {
        mca_extent_t *re = &a->ext[R];
        /* R 的起点恰为 off+len：把释放段并入 R 的左侧。
         * 起点左移到 off、长度增加 len；排他终点不变，end 映射保持有效。 */
        a->ext_start[re->off] = MCA_EXT_NONE;
        re->off = off;
        re->len += len;
        a->ext_start[off] = R;
    } else {
        int32_t idx = ext_new(a, off, len); /* 无邻接：建新段并写映射 */
        ext_link_head(a, idx);
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 句柄访问与校验和                                                    */
/* ------------------------------------------------------------------ */

static mca_handle_t *handle_get(mca_arena_t *a, uint64_t id) {
    if (!a || id == 0 || id > a->h_n) return NULL;
    mca_handle_t *hd = &a->h[id - 1];
    return hd->alive ? hd : NULL;
}

int mca_handle_info(const mca_arena_t *a, uint64_t id,
                    uint32_t *out_off, uint32_t *out_len,
                    uint64_t *out_checksum) {
    if (!a || id == 0 || id > a->h_n) return -1;
    const mca_handle_t *hd = &a->h[id - 1];
    if (!hd->alive) return -1;
    if (out_off) *out_off = hd->off;
    if (out_len) *out_len = hd->len;
    if (out_checksum) *out_checksum = hd->checksum;
    return 0;
}

void *mca_handle_data(mca_arena_t *a, uint64_t id) {
    mca_handle_t *hd = handle_get(a, id);
    if (!hd || !a->data || a->block_bytes == 0) return NULL;
    return a->data + (size_t)hd->off * a->block_bytes;
}

uint64_t mca_handle_checksum(const mca_arena_t *a, uint64_t id) {
    if (!a || id == 0 || id > a->h_n) return 0;
    const mca_handle_t *hd = &a->h[id - 1];
    if (!hd->alive || !a->data || a->block_bytes == 0) return 0;
    return mca_fnv1a64(a->data + (size_t)hd->off * a->block_bytes,
                       (size_t)hd->len * a->block_bytes);
}

int mca_handle_store_checksum(mca_arena_t *a, uint64_t id) {
    mca_handle_t *hd = handle_get(a, id);
    if (!hd) return -1;
    hd->checksum = mca_handle_checksum(a, id);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 整理                                                                */
/* ------------------------------------------------------------------ */

static int cmp_handle_off(const void *x, const void *y) {
    const mca_handle_t *const *px = (const mca_handle_t *const *)x;
    const mca_handle_t *const *py = (const mca_handle_t *const *)y;
    if ((*px)->off < (*py)->off) return -1;
    if ((*px)->off > (*py)->off) return 1;
    return 0;
}

int mca_compact(mca_arena_t *a, mca_compact_report_t *rep) {
    if (!a) return -1;
    uint64_t t0 = mca_now_ns();

    uint32_t free_before = 0, largest_before = 0, holes_before = 0;
    ext_scan(a, &free_before, &largest_before, &holes_before);
    uint32_t used_before = a->used_count;

    /* 收集存活句柄并按当前偏移升序（前向搬运保证目标地址 <= 源地址）。 */
    uint32_t alive = 0;
    for (size_t i = 0; i < a->h_n; i++) if (a->h[i].alive) alive++;
    mca_handle_t **order = NULL;
    if (alive) {
        order = (mca_handle_t **)xmalloc((size_t)alive * sizeof(*order));
        uint32_t k = 0;
        for (size_t i = 0; i < a->h_n; i++)
            if (a->h[i].alive) order[k++] = &a->h[i];
        qsort(order, alive, sizeof(*order), cmp_handle_off);
    }

    uint32_t w = 0;
    uint32_t relocated = 0;
    uint64_t moved_blocks = 0, bytes_moved = 0;
    int checksum_ok = 1;

    for (uint32_t k = 0; k < alive; k++) {
        mca_handle_t *hd = order[k];
        uint32_t new_off = w;
        size_t payload = (size_t)hd->len * a->block_bytes;

        if (new_off != hd->off) {
            if (a->data && payload) {
                /* w <= hd->off（见函数注释），memmove 对重叠也安全。 */
                memmove(a->data + (size_t)new_off * a->block_bytes,
                        a->data + (size_t)hd->off * a->block_bytes,
                        payload);
            }
            moved_blocks += hd->len;
            bytes_moved += payload;
            hd->off = new_off;
            relocated++;
        }
        w += hd->len;

        /* 搬迁后立即复核载荷校验和（若调用方登记过）。 */
        if (hd->checksum != 0 && a->data && payload) {
            uint64_t now_sum = mca_fnv1a64(
                a->data + (size_t)hd->off * a->block_bytes, payload);
            if (now_sum != hd->checksum) checksum_ok = 0;
        }
    }
    free(order);

    /* 重建占用位图：旧位图随搬运失效，按新句柄位置重新标记。 */
    memset(a->used, 0, (size_t)a->nblocks);
    for (size_t i = 0; i < a->h_n; i++) {
        if (a->h[i].alive) memset(a->used + a->h[i].off, 1, a->h[i].len);
    }
    a->used_count = w; /* 应与 used_before 相等 */

    /* 重建空闲表：旧段节点全部压入复用栈、清空边界映射，
     * 再建唯一一个连续段 [w, nblocks)。 */
    while (a->ext_head != MCA_EXT_NONE) {
        int32_t nx = a->ext[a->ext_head].next;
        ext_push_dead(a, a->ext_head);
        a->ext_head = nx;
    }
    ext_maps_reset(a);
    if (w < a->nblocks) {
        a->ext_head = ext_new(a, w, a->nblocks - w);
    } else {
        a->ext_head = MCA_EXT_NONE;
    }

    uint32_t free_after = 0, largest_after = 0, holes_after = 0;
    ext_scan(a, &free_after, &largest_after, &holes_after);

    a->compaction_count++;
    a->blocks_moved_total += moved_blocks;

    if (rep) {
        memset(rep, 0, sizeof(*rep));
        rep->abi = MCA_ABI;
        rep->nblocks = a->nblocks;
        rep->used_blocks = a->used_count;
        rep->free_before = free_before;
        rep->free_after = free_after;
        rep->largest_before = largest_before;
        rep->largest_after = largest_after;
        rep->holes_before = holes_before;
        rep->holes_after = holes_after;
        rep->handles_total = alive;
        rep->handles_relocated = relocated;
        rep->moved_blocks = moved_blocks;
        rep->bytes_moved = bytes_moved;
        rep->duration_ns = mca_now_ns() - t0;
        rep->frag_before = free_before ? 1.0 - (double)largest_before / free_before : 0.0;
        rep->frag_after  = free_after  ? 1.0 - (double)largest_after  / free_after  : 0.0;
        rep->free_unchanged      = (free_before == free_after) &&
                                   (free_after == a->nblocks - a->used_count);
        rep->contiguous_after    = (holes_after == (free_after ? 1u : 0u)) &&
                                   (largest_after == free_after);
        rep->occupied_preserved  = (a->used_count == used_before) &&
                                    (alive > 0 || used_before == 0);
        rep->checksum_ok         = checksum_ok;
        rep->ok = rep->free_unchanged && rep->contiguous_after &&
                  rep->occupied_preserved && rep->checksum_ok;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 统计与自检                                                          */
/* ------------------------------------------------------------------ */

int mca_stats(const mca_arena_t *a, mca_stats_t *st) {
    if (!a || !st) return -1;
    uint32_t free_total = 0, largest = 0, holes = 0;
    ext_scan(a, &free_total, &largest, &holes);
    memset(st, 0, sizeof(*st));
    st->abi = MCA_ABI;
    st->nblocks = a->nblocks;
    st->block_bytes = a->block_bytes;
    st->used_blocks = a->used_count;
    st->free_blocks = a->nblocks - a->used_count;
    st->largest_free_run = largest;
    st->free_hole_count = holes;
    st->fragmentation_rate = free_total ? 1.0 - (double)largest / free_total : 0.0;
    st->alloc_attempts = a->alloc_attempts;
    st->alloc_failures = a->alloc_failures;
    st->compaction_count = a->compaction_count;
    st->blocks_moved_total = a->blocks_moved_total;
    st->auto_compact = a->auto_compact ? 1 : 0;
    return 0;
}

int mca_verify(const mca_arena_t *a, char *errbuf, size_t errlen) {
    if (errbuf && errlen) errbuf[0] = '\0';
    #define MCA_ERR(...) do { if (errbuf && errlen) snprintf(errbuf, errlen, __VA_ARGS__); return -1; } while (0)
    if (!a) MCA_ERR("null arena");

    /* 1) 空闲段链表：链接完整、边界映射一致、范围合法、互不重叠、求和正确。
     *    链表不保证偏移有序（表头插入），故用逐块标记检测重叠。 */
    uint32_t sum_free = 0;
    unsigned char *fmark = (unsigned char *)calloc(a->nblocks, 1);
    if (!fmark) MCA_ERR("oom in verify");
    int32_t prev_seen = MCA_EXT_NONE;
    for (int32_t i = a->ext_head; i != MCA_EXT_NONE; ) {
        const mca_extent_t *e = &a->ext[i];
        if (e->len == 0) { free(fmark); MCA_ERR("extent %d has zero length", i); }
        uint32_t eend = e->off + e->len;
        if ((uint64_t)eend > a->nblocks) { free(fmark); MCA_ERR("extent %d [%u,%u) out of range N=%u", i, e->off, e->len, a->nblocks); }
        if (e->prev != prev_seen) { free(fmark); MCA_ERR("extent prev link broken at %d", i); }
        if (prev_seen != MCA_EXT_NONE && a->ext[prev_seen].next != i) {
            free(fmark); MCA_ERR("extent forward link broken at %d", i);
        }
        if (a->ext_start[e->off] != i || a->ext_end[eend] != i) {
            free(fmark); MCA_ERR("boundary map out of sync at extent %d", i);
        }
        for (uint32_t k = 0; k < e->len; k++) {
            uint32_t b = e->off + k;
            if (fmark[b]) { free(fmark); MCA_ERR("free extents overlap at block %u", b); }
            fmark[b] = 1;
        }
        sum_free += e->len;
        prev_seen = i;
        i = e->next;
    }
    if (a->ext_head != MCA_EXT_NONE && a->ext[prev_seen].next != MCA_EXT_NONE) {
        free(fmark); MCA_ERR("extent tail next is not NONE");
    }
    if (sum_free != a->nblocks - a->used_count) {
        free(fmark); MCA_ERR("free sum %u != N-used %u", sum_free, a->nblocks - a->used_count);
    }

    /* 2) 句柄：合法、不重叠、落在 used 位图上。 */
    unsigned char *mark = (unsigned char *)calloc(a->nblocks, 1);
    if (!mark) { free(fmark); MCA_ERR("oom in verify"); }
    uint32_t handle_blocks = 0, alive_n = 0;
    for (size_t i = 0; i < a->h_n; i++) {
        const mca_handle_t *hd = &a->h[i];
        if (!hd->alive) continue;
        alive_n++;
        if (hd->id != i + 1) { free(mark); free(fmark); MCA_ERR("handle id mismatch at slot %zu", i); }
        if ((uint64_t)hd->off + hd->len > a->nblocks) {
            free(mark); free(fmark); MCA_ERR("handle %llu out of range", (unsigned long long)hd->id);
        }
        for (uint32_t k = 0; k < hd->len; k++) {
            uint32_t b = hd->off + k;
            if (mark[b]) { free(mark); free(fmark); MCA_ERR("handles overlap at block %u", b); }
            mark[b] = 1;
            if (!a->used[b]) { free(mark); free(fmark); MCA_ERR("used bitmap misses block %u", b); }
        }
        handle_blocks += hd->len;
    }
    if (handle_blocks != a->used_count) {
        free(mark); free(fmark); MCA_ERR("handle blocks %u != used_count %u", handle_blocks, a->used_count);
    }

    /* 3) 逐块三分一致：used 位图 == 句柄标记；每块恰好属于已用或空闲之一。 */
    for (uint32_t b = 0; b < a->nblocks; b++) {
        if (a->used[b] != mark[b]) { free(mark); free(fmark); MCA_ERR("bitmap/handle mismatch at block %u", b); }
        if (a->used[b] && fmark[b]) { free(mark); free(fmark); MCA_ERR("block %u both used and free", b); }
        if (!a->used[b] && !fmark[b]) { free(mark); free(fmark); MCA_ERR("block %u neither used nor free", b); }
    }
    free(mark);
    free(fmark);
    (void)alive_n;
    return 0;
    #undef MCA_ERR
}
