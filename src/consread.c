#include "consread.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * 一致性读引擎实现。
 *
 * 旧实现的病根是 cr_get 只比对 key、忽略 ver，并且返回数组里“第一个同键”
 * 的槽位——写入顺序一变、版本一多，按旧版本读就会拿到别的版本的值，
 * 而返回值始终是成功。这里的查找键是完整的 (key, ver)：
 *
 *   键表   : 开址哈希 key(int) -> cr_key_t（10000 键量级）
 *   版本表 : 每个键两套互斥索引——
 *            dense: 下标即版本号的连续数组，1..N 连续版本时 O(1) 直取，
 *                    随机读也只落到 8~16MB 的连续数组（L3 内）；
 *            ht   : 开址哈希，用于版本号稀疏/跨度巨大或乱序且首版号很大的情况。
 *
 * 所有版本值都以 int 按值复制进版本槽，不存在指向调用方缓冲的指针，
 * 因此后续写入或缓冲复用都不可能改写已经落盘/驻留的旧版本。
 */

#define CR_KEY_CAP_INIT 16u
#define CR_VER_CAP_INIT 16u
/* 稠密数组容量硬上限：2^22 个槽 × sizeof(cr_vslot_t)=12B ≈ 48MB。 */
#define CR_DENSE_CAP_MAX (1u << 22)

typedef struct cr_vslot {
    unsigned ver;
    int val;
    unsigned used;
} cr_vslot_t;

typedef struct cr_key {
    int key;
    unsigned used;

    /* 稠密直取索引：dense[ver] 即版本 ver 的槽（dense[0] 保留给 ver==0）。 */
    cr_vslot_t *dense;
    uint32_t dense_cap;

    /* 稀疏版本哈希（与 dense 互斥，迁移后 dense 置 NULL）。 */
    cr_vslot_t *ht;
    uint32_t ht_cap;

    uint32_t nver;
} cr_key_t;

typedef struct cr_engine {
    cr_key_t *keys;
    uint32_t cap;
    uint32_t nkey;
    unsigned long long nput;
} cr_engine_t;

static uint32_t cr_hash32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

static uint32_t cr_next_pow2_ge(uint64_t x) {
    uint64_t p = 1;
    while (p < x) {
        p <<= 1;
        if (p > (1ull << 31)) return UINT32_MAX;
    }
    return (uint32_t)p;
}

/* ---------------- 键表 ---------------- */

static const cr_key_t *key_lookup_const(const cr_engine_t *e, int key) {
    if (e == NULL || e->keys == NULL || e->cap == 0) return NULL;
    uint32_t mask = e->cap - 1;
    uint32_t i = cr_hash32((uint32_t)(unsigned)key) & mask;
    while (e->keys[i].used) {
        if (e->keys[i].key == key) return &e->keys[i];
        i = (i + 1) & mask;
    }
    return NULL;
}

static int key_resize(cr_engine_t *e, uint32_t new_cap) {
    cr_key_t *old = e->keys;
    uint32_t old_cap = e->cap;
    cr_key_t *nk = (cr_key_t *)calloc(new_cap, sizeof(cr_key_t));
    if (nk == NULL) return -1;
    e->keys = nk;
    e->cap = new_cap;
    for (uint32_t i = 0; i < old_cap; i++) {
        if (!old[i].used) continue;
        uint32_t mask = new_cap - 1;
        uint32_t j = cr_hash32((uint32_t)(unsigned)old[i].key) & mask;
        while (nk[j].used) j = (j + 1) & mask;
        /* 浅拷贝 cr_key_t：dense/ht 指针所有权随槽位一起转移，旧数组只释放外壳。 */
        nk[j] = old[i];
    }
    free(old);
    return 0;
}

static cr_key_t *key_get_or_create(cr_engine_t *e, int key) {
    uint32_t mask = e->cap - 1;
    uint32_t i = cr_hash32((uint32_t)(unsigned)key) & mask;
    while (e->keys[i].used) {
        if (e->keys[i].key == key) return &e->keys[i];
        i = (i + 1) & mask;
    }
    if ((uint64_t)(e->nkey + 1) * 10u >= (uint64_t)e->cap * 7u) {
        if (key_resize(e, e->cap * 2u) != 0) return NULL;
        mask = e->cap - 1;
        i = cr_hash32((uint32_t)(unsigned)key) & mask;
        while (e->keys[i].used) {
            if (e->keys[i].key == key) return &e->keys[i];
            i = (i + 1) & mask;
        }
    }
    cr_key_t *k = &e->keys[i];
    memset(k, 0, sizeof(*k));
    k->used = 1;
    k->key = key;
    k->dense_cap = CR_VER_CAP_INIT;
    k->dense = (cr_vslot_t *)calloc(CR_VER_CAP_INIT, sizeof(cr_vslot_t));
    if (k->dense == NULL) {
        k->used = 0;
        return NULL;
    }
    e->nkey++;
    return k;
}

/* ---------------- 版本索引 ---------------- */

static int dense_grow(cr_key_t *k, uint32_t need_index) {
    uint32_t need_cap = cr_next_pow2_ge((uint64_t)need_index + 1u);
    if (need_cap == UINT32_MAX || need_cap > CR_DENSE_CAP_MAX) return -1;
    if (need_cap <= k->dense_cap) return 0;
    cr_vslot_t *nd = (cr_vslot_t *)realloc(k->dense, (size_t)need_cap * sizeof(cr_vslot_t));
    if (nd == NULL) return -1;
    memset(nd + k->dense_cap, 0, (size_t)(need_cap - k->dense_cap) * sizeof(cr_vslot_t));
    k->dense = nd;
    k->dense_cap = need_cap;
    return 0;
}

/* 把稠密数组里的全部版本迁移到开址哈希，用于稀疏/超大版本号。 */
static int migrate_dense_to_ht(cr_key_t *k) {
    uint64_t want = (uint64_t)k->nver * 4u + CR_VER_CAP_INIT;
    uint32_t cap = cr_next_pow2_ge(want);
    if (cap == UINT32_MAX) return -1;
    cr_vslot_t *ht = (cr_vslot_t *)calloc(cap, sizeof(cr_vslot_t));
    if (ht == NULL) return -1;
    uint32_t mask = cap - 1;
    for (uint32_t i = 0; i < k->dense_cap; i++) {
        if (!k->dense[i].used) continue;
        uint32_t j = cr_hash32(k->dense[i].ver) & mask;
        while (ht[j].used) j = (j + 1) & mask;
        ht[j] = k->dense[i];
    }
    free(k->dense);
    k->dense = NULL;
    k->dense_cap = 0;
    k->ht = ht;
    k->ht_cap = cap;
    return 0;
}

static int ht_resize(cr_key_t *k, uint32_t new_cap) {
    cr_vslot_t *old = k->ht;
    uint32_t old_cap = k->ht_cap;
    cr_vslot_t *nh = (cr_vslot_t *)calloc(new_cap, sizeof(cr_vslot_t));
    if (nh == NULL) return -1;
    uint32_t mask = new_cap - 1;
    for (uint32_t i = 0; i < old_cap; i++) {
        if (!old[i].used) continue;
        uint32_t j = cr_hash32(old[i].ver) & mask;
        while (nh[j].used) j = (j + 1) & mask;
        nh[j] = old[i];
    }
    free(old);
    k->ht = nh;
    k->ht_cap = new_cap;
    return 0;
}

/* 稀疏哈希写入/更新；返回 1 成功，0 内存不足。 */
static int ht_put(cr_key_t *k, unsigned ver, int val) {
    if (k->ht == NULL) {
        k->ht_cap = CR_VER_CAP_INIT;
        k->ht = (cr_vslot_t *)calloc(k->ht_cap, sizeof(cr_vslot_t));
        if (k->ht == NULL) return 0;
    }
    for (;;) {
        uint32_t mask = k->ht_cap - 1;
        uint32_t i = cr_hash32(ver) & mask;
        while (k->ht[i].used) {
            if (k->ht[i].ver == ver) {
                k->ht[i].val = val; /* 同版本重写：值替换，槽位不变 */
                return 1;
            }
            i = (i + 1) & mask;
        }
        if ((uint64_t)(k->nver + 1) * 10u >= (uint64_t)k->ht_cap * 7u) {
            if (ht_resize(k, k->ht_cap * 2u) != 0) return 0;
            continue;
        }
        k->ht[i].used = 1;
        k->ht[i].ver = ver;
        k->ht[i].val = val; /* int 按值复制：与调用方缓冲/后续写入彻底解耦 */
        k->nver++;
        return 1;
    }
}

static int key_put_version(cr_key_t *k, unsigned ver, int val) {
    if (k->dense != NULL) {
        if (ver < k->dense_cap) {
            cr_vslot_t *s = &k->dense[ver];
            if (s->used && s->ver == ver) {
                s->val = val;
                return 1;
            }
            s->used = 1;
            s->ver = ver;
            s->val = val;
            k->nver++;
            return 1;
        }
        /* 版本号超出当前稠密跨度：够稠密/够小就扩数组，否则迁移到稀疏哈希。 */
        uint32_t need_cap = cr_next_pow2_ge((uint64_t)ver + 1u);
        int keep_dense =
            need_cap != UINT32_MAX && need_cap <= CR_DENSE_CAP_MAX &&
            (need_cap <= 4096u ||
             (uint64_t)need_cap <= (uint64_t)(k->nver + 1) * 8u);
        if (keep_dense) {
            if (dense_grow(k, ver) != 0) return 0;
            cr_vslot_t *s = &k->dense[ver];
            s->used = 1;
            s->ver = ver;
            s->val = val;
            k->nver++;
            return 1;
        }
        if (migrate_dense_to_ht(k) != 0) return 0;
        /* 迁移后落入稀疏路径 */
    }
    return ht_put(k, ver, val);
}

static const cr_vslot_t *ver_lookup(const cr_key_t *k, unsigned ver) {
    if (k->dense != NULL && ver < k->dense_cap) {
        const cr_vslot_t *s = &k->dense[ver];
        if (s->used && s->ver == ver) return s;
        return NULL;
    }
    if (k->ht != NULL) {
        uint32_t mask = k->ht_cap - 1;
        uint32_t i = cr_hash32(ver) & mask;
        while (k->ht[i].used) {
            if (k->ht[i].ver == ver) return &k->ht[i];
            i = (i + 1) & mask;
        }
    }
    return NULL;
}

static int cmp_vslot_ver(const void *a, const void *b) {
    unsigned va = ((const cr_vslot_t *)a)->ver;
    unsigned vb = ((const cr_vslot_t *)b)->ver;
    return (va > vb) - (va < vb);
}

/* ---------------- 出厂 API ---------------- */

void cr_init(crtab_t *t) {
    if (t == NULL) return;
    memset(t, 0, sizeof(*t));
    cr_engine_t *e = (cr_engine_t *)calloc(1, sizeof(cr_engine_t));
    if (e == NULL) return;
    e->cap = CR_KEY_CAP_INIT;
    e->keys = (cr_key_t *)calloc(e->cap, sizeof(cr_key_t));
    if (e->keys == NULL) {
        free(e);
        return;
    }
    t->priv = e;
}

void cr_destroy(crtab_t *t) {
    if (t == NULL) return;
    cr_engine_t *e = (cr_engine_t *)t->priv;
    if (e != NULL) {
        for (uint32_t i = 0; i < e->cap; i++) {
            if (!e->keys[i].used) continue;
            free(e->keys[i].dense);
            free(e->keys[i].ht);
        }
        free(e->keys);
        free(e);
        t->priv = NULL;
    }
    t->n = 0;
}

int cr_put(crtab_t *t, int key, int val, unsigned ver) {
    if (t == NULL) return 0;
    cr_engine_t *e = (cr_engine_t *)t->priv;
    if (e == NULL) {
        cr_init(t);
        e = (cr_engine_t *)t->priv;
        if (e == NULL) return 0;
    }
    cr_key_t *k = key_get_or_create(e, key);
    if (k == NULL) return 0;
    if (key_put_version(k, ver, val) == 0) return 0;
    e->nput++;
    return 1;
}

int cr_get(const crtab_t *t, int key, unsigned ver, int *val) {
    if (t == NULL || val == NULL || t->priv == NULL) return 0;
    const cr_engine_t *e = (const cr_engine_t *)t->priv;
    const cr_key_t *k = key_lookup_const(e, key);
    if (k == NULL) return 0;
    const cr_vslot_t *s = ver_lookup(k, ver);
    if (s == NULL) return 0;
    *val = s->val; /* 读到的是该版本写入时按值保存的数 */
    return 1;
}

int cr_list(const crtab_t *t, int key, unsigned *vers, int *vals, int max) {
    if (t == NULL || t->priv == NULL) return 0;
    const cr_engine_t *e = (const cr_engine_t *)t->priv;
    const cr_key_t *k = key_lookup_const(e, key);
    if (k == NULL) return 0;
    uint32_t n = k->nver;
    if (vers == NULL || vals == NULL || max <= 0) return (int)n;

    cr_vslot_t *tmp = (cr_vslot_t *)malloc((size_t)(n ? n : 1) * sizeof(cr_vslot_t));
    if (tmp == NULL) return (int)n;
    uint32_t m = 0;
    if (k->dense != NULL) {
        for (uint32_t i = 0; i < k->dense_cap; i++)
            if (k->dense[i].used) tmp[m++] = k->dense[i];
    } else if (k->ht != NULL) {
        for (uint32_t i = 0; i < k->ht_cap; i++)
            if (k->ht[i].used) tmp[m++] = k->ht[i];
    }
    qsort(tmp, (size_t)m, sizeof(cr_vslot_t), cmp_vslot_ver);
    int take = max < (int)m ? max : (int)m;
    for (int i = 0; i < take; i++) {
        vers[i] = tmp[i].ver;
        vals[i] = tmp[i].val;
    }
    free(tmp);
    return (int)n;
}

void cr_stats(const crtab_t *t, cr_stats_t *out) {
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (t == NULL || t->priv == NULL) return;
    const cr_engine_t *e = (const cr_engine_t *)t->priv;
    out->puts = e->nput;
    out->keys = e->nkey;
    for (uint32_t i = 0; i < e->cap; i++) {
        if (!e->keys[i].used) continue;
        out->versions += e->keys[i].nver;
        if (e->keys[i].dense != NULL) out->dense_keys++;
        else out->sparse_keys++;
    }
}
