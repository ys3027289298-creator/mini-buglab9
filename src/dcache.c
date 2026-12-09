#include "dcache.h"

#include <stdlib.h>
#include <string.h>

#if defined(__SSE4_2__)
#include <nmmintrin.h>
#endif

/* ---- 哈希 ------------------------------------------------------------- */

/*
 * 键哈希：启用 SSE4.2（Makefile 的 O3/bench/lib 目标用 -march=x86-64-v3）
 * 时走 CRC32 指令（短键 3~4 条 crc32，依赖链短、分布好）；
 * 否则用 4 字节块 FNV 式混合 + fmix32 雪崩的便携实现（ASan/默认 make 路径）。
 * 两种实现都返回 32 位哈希，桶掩码取低位。
 */
static inline uint32_t dc_hash(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    size_t len = strlen(s);
#if defined(__SSE4_2__)
    uint32_t h = 0x811c9dc5u ^ (uint32_t)len;
    size_t i = 0;
    for (; i + 4 <= len; i += 4) {
        uint32_t w;
        memcpy(&w, p + i, sizeof(w));
        h = (uint32_t)_mm_crc32_u32(h, w);
    }
    for (; i < len; ++i) h = (uint32_t)_mm_crc32_u8(h, p[i]);
    return h;
#else
    uint32_t h = 2166136261u ^ (uint32_t)len;
    size_t i = 0;
    for (; i + 4 <= len; i += 4) {
        uint32_t w;
        memcpy(&w, p + i, sizeof(w)); /* 允许非对齐 */
        h ^= w;
        h *= 16777619u;
    }
    for (; i < len; ++i) {
        h ^= (uint32_t)p[i];
        h *= 16777619u;
    }
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
#endif
}

static uint32_t dc_next_pow2(uint32_t x) {
    uint32_t p = 1;
    while (p < x) p <<= 1;
    return p;
}

/* ---- LRU 双链（表头 MRU，表尾 LRU，下标 -1 为端点） ------------------- */

static void lru_unlink(dctab_t *t, int32_t s) {
    dcent_t *e = &t->e[s];
    int32_t p = e->lru_prev;
    int32_t n = e->lru_next;
    if (p >= 0) t->e[p].lru_next = n;
    else        t->lru_head = n;
    if (n >= 0) t->e[n].lru_prev = p;
    else        t->lru_tail = p;
    e->lru_prev = e->lru_next = -1;
}

static void lru_push_head(dctab_t *t, int32_t s) {
    dcent_t *e = &t->e[s];
    e->lru_prev = -1;
    e->lru_next = t->lru_head;
    if (t->lru_head >= 0) t->e[t->lru_head].lru_prev = s;
    else                  t->lru_tail = s;
    t->lru_head = s;
}

static inline void lru_touch(dctab_t *t, int32_t s) {
    if (t->lru_head == s) return;
    lru_unlink(t, s);
    lru_push_head(t, s);
}

/* ---- 哈希桶单链（头插；删除时沿链找前驱，装载因子 <=0.5 链很短） ------ */

static void hash_push(dctab_t *t, uint32_t b, int32_t s) {
    t->e[s].h_next = t->bucket[b];
    t->bucket[b] = s;
}

static void hash_unlink(dctab_t *t, uint32_t b, int32_t s) {
    int32_t prev = -1;
    for (int32_t x = t->bucket[b]; x >= 0; prev = x, x = t->e[x].h_next) {
        if (x == s) {
            int32_t nxt = t->e[s].h_next;
            if (prev >= 0) t->e[prev].h_next = nxt;
            else           t->bucket[b] = nxt;
            t->e[s].h_next = -1;
            return;
        }
    }
}

/* 按键在哈希链上找槽位；out_h 返回该键哈希（可为 NULL） */
static int32_t hash_find(const dctab_t *t, const char *name, uint32_t *out_h) {
    uint32_t h = dc_hash(name);
    if (out_h) *out_h = h;
    uint32_t b = h & t->mask;
    for (int32_t s = t->bucket[b]; s >= 0; s = t->e[s].h_next) {
        const dcent_t *e = &t->e[s];
        if (strcmp(e->name, name) == 0) return s;
    }
    return -1;
}

/* 取一个可用槽位：未满用顺序新槽，满则淘汰 LRU 表尾 */
static int32_t alloc_slot(dctab_t *t) {
    if (t->n < t->cap) {
        int32_t s = (int32_t)t->n++;
        t->st.size = t->n;
        return s;
    }
    int32_t s = t->lru_tail;
    if (s < 0) return -1; /* 理论不可达 */
    uint32_t vb = t->e[s].hash & t->mask; /* 免重算哈希 */
    hash_unlink(t, vb, s);
    lru_unlink(t, s);
    t->st.evictions++;
    return s;
}

static void slot_init(dctab_t *t, int32_t s, const char *name, int ino,
                      uint32_t hits, uint32_t h) {
    dcent_t *e = &t->e[s];
    size_t len = strlen(name);
    if (len > DC_NAME_MAX) len = DC_NAME_MAX; /* 安全截断，保证 NUL 结尾 */
    memcpy(e->name, name, len);
    e->name[len] = '\0';
    e->ino = ino;
    e->hits = hits;
    e->hash = h;
    e->reserved[0] = e->reserved[1] = 0;
    lru_push_head(t, s);
    hash_push(t, h & t->mask, s);
}

/* ---- 公开 API --------------------------------------------------------- */

int dc_init_cap(dctab_t *t, uint32_t cap) {
    if (t == NULL) return 0;
    memset(t, 0, sizeof(*t));
    if (cap == 0) cap = DC;
    if (cap > DC_CAP_MAX) cap = DC_CAP_MAX;

    /* 桶数取 2 的幂且让装载因子 <= 0.5 */
    uint32_t nb = dc_next_pow2(cap);
    while (nb < cap * 2u) nb <<= 1;

    /* 条目数组按 64 字节对齐：dcent_t 恰好 64 字节，一槽一缓存行 */
    size_t bytes = (size_t)cap * sizeof(dcent_t);
    dcent_t *e = (dcent_t *)aligned_alloc(64, bytes);
    if (e == NULL) e = (dcent_t *)calloc(cap, sizeof(dcent_t));
    int32_t *bucket = (int32_t *)malloc((size_t)nb * sizeof(int32_t));
    if (e == NULL || bucket == NULL) {
        free(e);
        free(bucket);
        memset(t, 0, sizeof(*t));
        return 0;
    }
    memset(e, 0, bytes);
    for (uint32_t i = 0; i < nb; ++i) bucket[i] = -1;

    t->e = e;
    t->bucket = bucket;
    t->cap = cap;
    t->mask = nb - 1;
    t->n = 0;
    t->lru_head = -1;
    t->lru_tail = -1;
    t->now = 0;
    t->st.capacity = cap;
    t->st.size = 0;
    return 1;
}

void dc_init(dctab_t *t) {
    (void)dc_init_cap(t, DC);
}

void dc_destroy(dctab_t *t) {
    if (t == NULL) return;
    free(t->e);
    free(t->bucket);
    t->e = NULL;
    t->bucket = NULL;
    t->cap = t->mask = t->n = 0;
    t->lru_head = t->lru_tail = -1;
}

dctab_t *dc_create(uint32_t cap) {
    dctab_t *t = (dctab_t *)malloc(sizeof(dctab_t));
    if (t == NULL) return NULL;
    if (!dc_init_cap(t, cap)) {
        free(t);
        return NULL;
    }
    return t;
}

void dc_free(dctab_t *t) {
    if (t == NULL) return;
    dc_destroy(t);
    free(t);
}

void dc_reset(dctab_t *t) {
    if (t == NULL || t->e == NULL) return;
    uint32_t cap = t->cap;
    memset(t->e, 0, (size_t)cap * sizeof(dcent_t));
    uint32_t nb = t->mask + 1;
    for (uint32_t i = 0; i < nb; ++i) t->bucket[i] = -1;
    memset(&t->st, 0, sizeof(t->st));
    t->st.capacity = cap;
    t->n = 0;
    t->lru_head = t->lru_tail = -1;
    t->now = 0;
}

int dc_lookup(dctab_t *t, const char *name, int *ino) {
    if (t == NULL || name == NULL) return 0;
    t->st.lookups++;
    int32_t s = hash_find(t, name, NULL);
    if (s < 0) {
        t->st.misses++;
        return 0;
    }
    dcent_t *e = &t->e[s];
    e->hits++;
    t->now++;
    lru_touch(t, s);
    t->st.hits++;
    if (ino) *ino = e->ino;
    return 1;
}

int dc_add(dctab_t *t, const char *name, int ino) {
    if (t == NULL || name == NULL) return 0;
    t->st.adds++;

    uint32_t h;
    int32_t s = hash_find(t, name, &h);
    if (s >= 0) {
        dcent_t *e = &t->e[s];
        e->ino = ino;
        t->now++;
        lru_touch(t, s);
        t->st.updates++;
        return 0; /* 键已存在，更新 */
    }

    s = alloc_slot(t);
    if (s < 0) return 0;
    slot_init(t, s, name, ino, 0u, h);
    t->st.inserts++;
    return 1; /* 新插入 */
}

int dc_restore(dctab_t *t, const char *name, int ino, uint64_t hits) {
    if (t == NULL || name == NULL) return 0;
    t->st.adds++;

    uint32_t h;
    int32_t s = hash_find(t, name, &h);
    if (s >= 0) {
        dcent_t *e = &t->e[s];
        e->ino = ino;
        if (hits > e->hits) e->hits = (uint32_t)(hits > UINT32_MAX ? UINT32_MAX : hits);
        t->now++;
        lru_touch(t, s);
        t->st.updates++;
        return 0;
    }

    s = alloc_slot(t);
    if (s < 0) return 0;
    uint32_t h32 = hits > UINT32_MAX ? UINT32_MAX : (uint32_t)hits;
    slot_init(t, s, name, ino, h32, h);
    t->st.inserts++;
    return 1;
}

uint32_t dc_size(const dctab_t *t) { return t ? t->n : 0; }
uint32_t dc_capacity(const dctab_t *t) { return t ? t->cap : 0; }

void dc_get_stats(const dctab_t *t, dc_stats_t *out) {
    if (t == NULL || out == NULL) return;
    *out = t->st;
    out->size = t->n;
    out->capacity = t->cap;
}

double dc_hit_rate(const dctab_t *t) {
    if (t == NULL || t->st.lookups == 0) return 0.0;
    return (double)t->st.hits / (double)t->st.lookups;
}

uint32_t dc_snapshot(const dctab_t *t, dc_row_t *rows, uint32_t max) {
    if (t == NULL || rows == NULL || max == 0) return 0;
    uint32_t k = 0;
    for (int32_t s = t->lru_head; s >= 0 && k < max; s = t->e[s].lru_next) {
        const dcent_t *e = &t->e[s];
        rows[k].name = e->name;
        rows[k].ino = e->ino;
        rows[k].hits = e->hits;
        k++;
    }
    return k;
}

uint32_t dc_foreach(const dctab_t *t, int (*fn)(void *ctx, const dc_row_t *row), void *ctx) {
    if (t == NULL || fn == NULL) return 0;
    uint32_t k = 0;
    for (int32_t s = t->lru_head; s >= 0; s = t->e[s].lru_next) {
        dc_row_t row = { t->e[s].name, t->e[s].ino, t->e[s].hits };
        k++;
        if (fn(ctx, &row)) break;
    }
    return k;
}
