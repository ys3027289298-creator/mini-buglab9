#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* MADV_HUGEPAGE */
#endif
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/mman.h>
#endif
#include "snapchain.h"

/* 版本区/索引槽都按 2MB 对齐并建议大页，随机读的 TLB 开销小一个量级 */
static void *sc_bigalloc(size_t n) {
    void *p = NULL;
#ifdef __linux__
    if (n >= (1u << 21) && posix_memalign(&p, 1u << 21, n) == 0) {
        madvise(p, n, MADV_HUGEPAGE);
        return p;
    }
#endif
    return malloc(n);
}

void sc_init(sct_t *t) {
    t->head = t->tail = NULL;
    t->max_seq = 0;
    t->arena = NULL;
    t->aused = t->acap = 0;
    t->slot = NULL;
    t->nslot = 0;
    t->nkey = 0;
}

void sc_free(sct_t *t) {
    while (t->head) {
        scblk_t *b = t->head;
        t->head = b->next;
        free(b);
    }
    free(t->arena);
    free(t->slot);
    sc_init(t);
}

static unsigned sc_hash(int key) {
    return (unsigned)key * 2654435769u; /* 乘散列，高位取槽 */
}

/* 空槽的 cap 为 0（版本链在首次写入时分配，分配即非空） */
static scchain_t *sc_find(const sct_t *t, int key) {
    if (!t->nslot) return NULL;
    unsigned i = sc_hash(key) >> 16;
    i &= (unsigned)(t->nslot - 1);
    while (t->slot[i].cap) {
        if (t->slot[i].key == key) return &t->slot[i];
        i = (i + 1) & (unsigned)(t->nslot - 1);
    }
    return NULL;
}

static int sc_grow(sct_t *t) {
    int nn = t->nslot ? t->nslot * 2 : 64;
    scchain_t *ns = sc_bigalloc((size_t)nn * sizeof *ns);
    if (!ns) return 0;
    memset(ns, 0, (size_t)nn * sizeof *ns);
    for (int i = 0; i < t->nslot; i++) {
        if (!t->slot[i].cap) continue;
        unsigned j = sc_hash(t->slot[i].key) >> 16;
        j &= (unsigned)(nn - 1);
        while (ns[j].cap) j = (j + 1) & (unsigned)(nn - 1);
        ns[j] = t->slot[i];
    }
    free(t->slot);
    t->slot = ns;
    t->nslot = nn;
    return 1;
}

/* 找到键的版本链；没有则预留一个槽（首个版本写入后才算数） */
static scchain_t *sc_chain(sct_t *t, int key, int *fresh) {
    scchain_t *c = sc_find(t, key);
    if (c) { *fresh = 0; return c; }
    if ((t->nkey + 1) * 10 >= t->nslot * 7 && !sc_grow(t)) return NULL;
    unsigned i = sc_hash(key) >> 16;
    i &= (unsigned)(t->nslot - 1);
    while (t->slot[i].cap) i = (i + 1) & (unsigned)(t->nslot - 1);
    t->slot[i].key = key;
    *fresh = 1;
    return &t->slot[i];
}

/* 版本区满了先压实：活链紧凑搬入新区，搬家产生的碎片随旧区释放，
 * 让读路径的驻留集只比活数据大一点，而不是随写入历史无限涨 */
static int sc_arena_reserve(sct_t *t, unsigned extra) {
    if (t->aused + extra <= t->acap) return 1;
    unsigned live = extra;
    for (int i = 0; i < t->nslot; i++) live += t->slot[i].cap;
    unsigned na = t->acap ? t->acap : 1 << 16;
    if (na < live) na = live;
    na += na / 2;
    scver_t *nv = sc_bigalloc((size_t)na * sizeof *nv);
    if (!nv) return 0;
    unsigned at = 0;
    for (int i = 0; i < t->nslot; i++) {
        scchain_t *c = &t->slot[i];
        if (!c->cap) continue;
        memcpy(nv + at, t->arena + c->off, (size_t)c->len * sizeof *nv);
        c->off = at;
        at += c->cap;
    }
    free(t->arena);
    t->arena = nv;
    t->aused = at;
    t->acap = na;
    return 1;
}

/* 链在版本区里整体搬到一个更大的位置，旧空间等下次压实回收 */
static int sc_chain_grow(sct_t *t, scchain_t *c) {
    unsigned ncap = c->cap ? c->cap + c->cap / 2 : 4;
    if (!sc_arena_reserve(t, ncap)) return 0;
    if (c->len)
        memcpy(t->arena + t->aused, t->arena + c->off, (size_t)c->len * sizeof(scver_t));
    c->off = t->aused;
    t->aused += ncap;
    c->cap = ncap;
    return 1;
}

int sc_put(sct_t *t, int key, int val) {
    int fresh;
    scchain_t *c = sc_chain(t, key, &fresh);
    if (!c) return 0;
    if (c->len == (int)c->cap && !sc_chain_grow(t, c)) return 0;
    if (!t->tail || t->tail->len == SC_BLK) {
        /* 分裂：尾块满了，接一块新的在链尾。
         * 序号来自 max_seq 计数器，与块边界无关，分裂后仍然连续。 */
        scblk_t *b = malloc(sizeof *b);
        if (!b) return 0;
        b->next = NULL;
        b->len = 0;
        if (t->tail) t->tail->next = b;
        else t->head = b;
        t->tail = b;
    }
    int seq = ++t->max_seq;
    t->tail->n[t->tail->len++] = (scnode_t){ seq, key, val };
    t->arena[c->off + c->len++] = (scver_t){ seq, val };
    t->nkey += fresh;
    return seq;
}

int sc_at(const sct_t *t, int key, int seq, int *val) {
    if (seq < 1 || seq > t->max_seq) return 0; /* 不存在的序号 */
    scchain_t *c = sc_find(t, key);
    if (!c || !c->len) return 0;
    const scver_t *v = t->arena + c->off;
    if (v[0].seq > seq) return 0; /* 该序号时键还没有版本 */
    /* 无分支二分：找最后一个 seq 不大于目标的版本 */
    int pos = 0, n = c->len;
    while (n > 0) {
        int half = n >> 1;
        int mid = pos + half;
        int le = v[mid].seq <= seq;
        pos = le ? mid + 1 : pos;
        n = le ? n - half - 1 : half;
    }
    *val = v[pos - 1].val;
    return 1;
}
