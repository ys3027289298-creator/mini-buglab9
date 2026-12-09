/*
 * txnengine.c —— 可伸缩事务写集冲突判定引擎。
 *
 * 热路径 te_judge/te_write 的判定只做哈希查找：
 *   1) (txn,key) 边表命中      -> 同一事务的重复写（SELF，R1）；
 *   2) 键索引无条目           -> 该键首次被写（CLEAN）；
 *   3) 键索引有条目且边不存在  -> 键上已有别的事务（CONFLICT，R2/R4）。
 * 表容量随规模倍增、负载因子 0.7 触发重哈希，因此 1 万事务 / 2 万键
 * 乃至更大规模都保持期望 O(1) 判定，且没有种子 txtab_t 的 32 条上限。
 */
#include "txnengine.h"

#include <stdlib.h>
#include <string.h>

/* ---------------- 基础哈希 ---------------- */

static uint64_t mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static uint64_t edge_key(uint32_t txn, uint32_t key) {
    return ((uint64_t)txn << 32) | (uint64_t)key; /* txn,key>=1，永不为 0 */
}

/* ---------------- (txn,key) 边集合（开放寻址） ---------------- */

typedef struct {
    uint64_t *slot; /* 0 表示空槽；边键不可能为 0 */
    uint32_t cap;   /* 2 的幂 */
    uint32_t size;
} eset_t;

static int eset_init(eset_t *s) {
    s->cap = 16;
    s->size = 0;
    s->slot = (uint64_t *)calloc(s->cap, sizeof(uint64_t));
    return s->slot ? 0 : -1;
}

static void eset_free(eset_t *s) {
    free(s->slot);
    s->slot = NULL;
    s->cap = s->size = 0;
}

static int eset_resize(eset_t *s, uint32_t new_cap) {
    uint64_t *ns = (uint64_t *)calloc(new_cap, sizeof(uint64_t));
    if (!ns) return -1;
    uint32_t mask = new_cap - 1;
    for (uint32_t i = 0; i < s->cap; i++) {
        uint64_t k = s->slot[i];
        if (k == 0) continue;
        uint32_t j = (uint32_t)(mix64(k) & (uint64_t)mask);
        while (ns[j] != 0) j = (j + 1) & mask;
        ns[j] = k;
    }
    free(s->slot);
    s->slot = ns;
    s->cap = new_cap;
    return 0;
}

static int eset_has(const eset_t *s, uint64_t k) {
    uint32_t mask = s->cap - 1;
    uint32_t j = (uint32_t)(mix64(k) & (uint64_t)mask);
    while (s->slot[j] != 0) {
        if (s->slot[j] == k) return 1;
        j = (j + 1) & mask;
    }
    return 0;
}

/* 插入边；返回 1=新插入，0=已存在，-1=内存不足。 */
static int eset_add(eset_t *s, uint64_t k) {
    if ((s->size + 1u) * 10u > s->cap * 7u) {
        if (eset_resize(s, s->cap * 2u) != 0) return -1;
    }
    uint32_t mask = s->cap - 1;
    uint32_t j = (uint32_t)(mix64(k) & (uint64_t)mask);
    while (s->slot[j] != 0) {
        if (s->slot[j] == k) return 0;
        j = (j + 1) & mask;
    }
    s->slot[j] = k;
    s->size++;
    return 1;
}

/* ---------------- 键索引（键 -> 首写事务/写者数） ---------------- */

typedef struct {
    uint32_t key;           /* 0 = 空槽（键 id 从 1 开始） */
    uint32_t first_txn;
    uint32_t distinct_txns;
    uint32_t total_writes;  /* 含同事务重复写 */
} kslot_t;

typedef struct {
    kslot_t *slot;
    uint32_t cap;
    uint32_t size;
} ktab_t;

static int ktab_init(ktab_t *t) {
    t->cap = 16;
    t->size = 0;
    t->slot = (kslot_t *)calloc(t->cap, sizeof(kslot_t));
    return t->slot ? 0 : -1;
}

static void ktab_free(ktab_t *t) {
    free(t->slot);
    t->slot = NULL;
    t->cap = t->size = 0;
}

static int ktab_resize(ktab_t *t, uint32_t new_cap) {
    kslot_t *ns = (kslot_t *)calloc(new_cap, sizeof(kslot_t));
    if (!ns) return -1;
    uint32_t mask = new_cap - 1;
    for (uint32_t i = 0; i < t->cap; i++) {
        if (t->slot[i].key == 0) continue;
        uint32_t j = (uint32_t)(mix64((uint64_t)t->slot[i].key) & (uint64_t)mask);
        while (ns[j].key != 0) j = (j + 1) & mask;
        ns[j] = t->slot[i];
    }
    free(t->slot);
    t->slot = ns;
    t->cap = new_cap;
    return 0;
}

static const kslot_t *ktab_find(const ktab_t *t, uint32_t key) {
    uint32_t mask = t->cap - 1;
    uint32_t j = (uint32_t)(mix64((uint64_t)key) & (uint64_t)mask);
    while (t->slot[j].key != 0) {
        if (t->slot[j].key == key) return &t->slot[j];
        j = (j + 1) & mask;
    }
    return NULL;
}

/* 查找或创建键槽；新建槽的 key 已填好，其余字段由调用方初始化。 */
static kslot_t *ktab_get_or_add(ktab_t *t, uint32_t key) {
    if ((t->size + 1u) * 10u > t->cap * 7u) {
        if (ktab_resize(t, t->cap * 2u) != 0) return NULL;
    }
    uint32_t mask = t->cap - 1;
    uint32_t j = (uint32_t)(mix64((uint64_t)key) & (uint64_t)mask);
    while (t->slot[j].key != 0) {
        if (t->slot[j].key == key) return &t->slot[j];
        j = (j + 1) & mask;
    }
    t->slot[j].key = key;
    t->size++;
    return &t->slot[j];
}

/* ---------------- 事务记录 ---------------- */

typedef struct {
    uint32_t id;
    uint8_t  status;    /* TE_TXN_* */
    uint8_t  relation;  /* 与任意事务写集相交（对称关系口径） */
    uint8_t  doomed;    /* 本事务的写入曾被判 CONFLICT（提交拒绝） */
    uint8_t  pad;
    uint32_t *keys;     /* 不同键，追加数组（仅新边时追加，天然去重） */
    uint32_t key_n;
    uint32_t key_cap;
    uint32_t write_n;   /* 写调用总数（含重复） */
} txnrec_t;

struct txnengine {
    eset_t edges;
    ktab_t keys;
    txnrec_t *tx;       /* 下标即 txn id；tx[0] 闲置 */
    uint32_t tx_cap;
    te_write_rec_t *wrec;
    uint64_t w_n, w_cap;
    te_conflict_t *crec;
    uint64_t c_n, c_cap;
    uint64_t self_n;
    uint64_t judge_n;
};

static txnrec_t *txn_lookup(const txnengine_t *e, uint32_t id) {
    if (id == 0 || id >= e->tx_cap) return NULL;
    return &e->tx[id];
}

/* 取得（必要时扩容并零初始化新区间）事务记录。 */
static txnrec_t *txn_get(txnengine_t *e, uint32_t id) {
    if (id == 0) return NULL;
    if (id < e->tx_cap) {
        if (e->tx[id].id == 0) e->tx[id].id = id;
        return &e->tx[id];
    }
    uint32_t nc = e->tx_cap ? e->tx_cap : 16u;
    while (nc <= id) nc *= 2u;
    txnrec_t *nt = (txnrec_t *)realloc(e->tx, (size_t)nc * sizeof(txnrec_t));
    if (!nt) return NULL;
    memset(nt + e->tx_cap, 0, (size_t)(nc - e->tx_cap) * sizeof(txnrec_t));
    e->tx = nt;
    e->tx_cap = nc;
    e->tx[id].id = id;
    return &e->tx[id];
}

static int txn_add_key(txnrec_t *t, uint32_t key) {
    if (t->key_n == t->key_cap) {
        uint32_t nc = t->key_cap ? t->key_cap * 2u : 4u;
        uint32_t *nk = (uint32_t *)realloc(t->keys, (size_t)nc * sizeof(uint32_t));
        if (!nk) return -1;
        t->keys = nk;
        t->key_cap = nc;
    }
    t->keys[t->key_n++] = key;
    return 0;
}

static int wrec_push(txnengine_t *e, te_write_rec_t r) {
    if (e->w_n == e->w_cap) {
        uint64_t nc = e->w_cap ? e->w_cap * 2 : 64;
        te_write_rec_t *nw = (te_write_rec_t *)realloc(e->wrec, (size_t)nc * sizeof(te_write_rec_t));
        if (!nw) return -1;
        e->wrec = nw;
        e->w_cap = nc;
    }
    e->wrec[e->w_n++] = r;
    return 0;
}

static int crec_push(txnengine_t *e, te_conflict_t c) {
    if (e->c_n == e->c_cap) {
        uint64_t nc = e->c_cap ? e->c_cap * 2 : 64;
        te_conflict_t *nc2 = (te_conflict_t *)realloc(e->crec, (size_t)nc * sizeof(te_conflict_t));
        if (!nc2) return -1;
        e->crec = nc2;
        e->c_cap = nc;
    }
    e->crec[e->c_n++] = c;
    return 0;
}

/* ---------------- 生命周期 ---------------- */

txnengine_t *te_new(void) {
    txnengine_t *e = (txnengine_t *)calloc(1, sizeof(*e));
    if (!e) return NULL;
    if (eset_init(&e->edges) != 0 || ktab_init(&e->keys) != 0) {
        eset_free(&e->edges);
        ktab_free(&e->keys);
        free(e);
        return NULL;
    }
    return e;
}

void te_free(txnengine_t *e) {
    if (!e) return;
    for (uint32_t i = 1; i < e->tx_cap; i++) free(e->tx[i].keys);
    free(e->tx);
    free(e->wrec);
    free(e->crec);
    eset_free(&e->edges);
    ktab_free(&e->keys);
    free(e);
}

void te_reset(txnengine_t *e) {
    if (!e) return;
    /* 只释放内部表并在原句柄上重建，不释放 e 本身。 */
    for (uint32_t i = 1; i < e->tx_cap; i++) free(e->tx[i].keys);
    free(e->tx);
    free(e->wrec);
    free(e->crec);
    eset_free(&e->edges);
    ktab_free(&e->keys);
    memset(e, 0, sizeof(*e));
    (void)eset_init(&e->edges);
    (void)ktab_init(&e->keys);
}

/* ---------------- 判定核心 ---------------- */

/* 纯查找判定；不修改任何状态。 */
static int judge_lookup(const txnengine_t *e, uint32_t txn, uint32_t key,
                        uint32_t *peer_out) {
    if (eset_has(&e->edges, edge_key(txn, key))) return TE_VERDICT_SELF;
    const kslot_t *k = ktab_find(&e->keys, key);
    if (!k) return TE_VERDICT_CLEAN;
    if (peer_out) *peer_out = k->first_txn;
    return TE_VERDICT_CONFLICT;
}

int te_judge(const txnengine_t *e, uint32_t txn, uint32_t key,
             uint32_t *peer_out) {
    if (!e || txn == 0 || key == 0) return -1;
    ((txnengine_t *)e)->judge_n++; /* 对象本身非 const 分配，计数合法 */
    return judge_lookup(e, txn, key, peer_out);
}

int te_begin(txnengine_t *e, uint32_t txn) {
    if (!e || txn == 0) return -1;
    return txn_get(e, txn) ? 0 : -1;
}

int te_write(txnengine_t *e, uint32_t txn, uint32_t key,
             uint32_t *peer_out, int *verdict_out) {
    if (!e || txn == 0 || key == 0) return -1;
    txnrec_t *t = txn_get(e, txn);
    if (!t) return -1;

    uint32_t peer = 0;
    int v = judge_lookup(e, txn, key, &peer);
    if (v < 0) return -1;

    uint32_t seq = t->write_n + 1;
    if (wrec_push(e, (te_write_rec_t){txn, key, seq}) != 0) return -1;
    t->write_n++;

    if (v == TE_VERDICT_SELF) {
        /* R1：同一事务对同一键的重复写，只计自写，不产生冲突事件。 */
        e->self_n++;
        kslot_t *k = (kslot_t *)ktab_find(&e->keys, key);
        if (k) k->total_writes++;
    } else {
        /* 新的 (txn,key) 不同键边。 */
        if (eset_add(&e->edges, edge_key(txn, key)) < 0) return -1;
        if (txn_add_key(t, key) != 0) return -1;
        kslot_t *k = ktab_get_or_add(&e->keys, key);
        if (!k) return -1;

        if (v == TE_VERDICT_CLEAN) {
            k->key = key;
            k->first_txn = txn;
            k->distinct_txns = 1;
            k->total_writes = 1;
        } else {
            /* R2/R4：键上已有不同事务（含已提交事务）。 */
            k->distinct_txns++;
            k->total_writes++;
            t->doomed = 1;
            t->status = (uint8_t)TE_TXN_CONFLICT;
            t->relation = 1;
            txnrec_t *p = txn_get(e, peer); /* peer 一定已存在 */
            if (p) p->relation = 1;          /* 冲突关系对称置位 */
            te_conflict_t c;
            c.newcomer = txn;
            c.peer = peer;
            c.key = key;
            c.phase = 0;
            c.seq = e->c_n + 1;
            if (crec_push(e, c) != 0) return -1;
        }
    }

    if (peer_out) *peer_out = peer;
    if (verdict_out) *verdict_out = v;
    return v == TE_VERDICT_CONFLICT ? 1 : 0;
}

int te_commit(txnengine_t *e, uint32_t txn) {
    if (!e || txn == 0) return -1;
    txnrec_t *t = txn_lookup(e, txn);
    if (!t) return -1;
    if (t->status == TE_TXN_ABORTED) return 1;
    if (t->doomed || t->status == TE_TXN_CONFLICT) {
        t->status = (uint8_t)TE_TXN_CONFLICT;
        return 1; /* 冲突事务提交被拒 */
    }
    t->status = (uint8_t)TE_TXN_COMMITTED; /* 写集保留，继续作为 R4 冲突源 */
    return 0;
}

int te_abort(txnengine_t *e, uint32_t txn) {
    if (!e || txn == 0) return -1;
    txnrec_t *t = txn_lookup(e, txn);
    if (!t) return -1;
    t->status = (uint8_t)TE_TXN_ABORTED;
    return 0;
}

int te_pair_conflict(const txnengine_t *e, uint32_t a, uint32_t b) {
    if (!e || a == 0 || b == 0 || a == b) return 0;
    const txnrec_t *ta = txn_lookup(e, a);
    const txnrec_t *tb = txn_lookup(e, b);
    if (!ta || !tb) return 0;
    /* 遍历键集较小的一方，到边表里查另一方是否也写过该键。 */
    const txnrec_t *small = ta->key_n <= tb->key_n ? ta : tb;
    const txnrec_t *other = small == ta ? tb : ta;
    for (uint32_t i = 0; i < small->key_n; i++) {
        if (eset_has(&e->edges, edge_key(other->id, small->keys[i]))) return 1;
    }
    return 0;
}

int te_txn_relation_conflict(const txnengine_t *e, uint32_t txn) {
    if (!e || txn == 0) return 0;
    const txnrec_t *t = txn_lookup(e, txn);
    return t ? (int)t->relation : 0;
}

int te_txn_status(const txnengine_t *e, uint32_t txn) {
    if (!e || txn == 0) return -1;
    const txnrec_t *t = txn_lookup(e, txn);
    return t ? (int)t->status : TE_TXN_ACTIVE;
}

uint32_t te_txn_key_count(const txnengine_t *e, uint32_t txn) {
    const txnrec_t *t = e ? txn_lookup(e, txn) : NULL;
    return t ? t->key_n : 0;
}

uint32_t te_txn_write_count(const txnengine_t *e, uint32_t txn) {
    const txnrec_t *t = e ? txn_lookup(e, txn) : NULL;
    return t ? t->write_n : 0;
}

uint32_t te_key_writer_count(const txnengine_t *e, uint32_t key) {
    if (!e || key == 0) return 0;
    const kslot_t *k = ktab_find(&e->keys, key);
    return k ? k->distinct_txns : 0;
}

uint32_t te_key_count(const txnengine_t *e) {
    return e ? e->keys.size : 0;
}

uint64_t te_write_count(const txnengine_t *e) { return e ? e->w_n : 0; }
uint64_t te_conflict_count(const txnengine_t *e) { return e ? e->c_n : 0; }
uint64_t te_self_write_count(const txnengine_t *e) { return e ? e->self_n : 0; }
uint64_t te_judge_count(const txnengine_t *e) { return e ? e->judge_n : 0; }

uint64_t te_conflict_total(const txnengine_t *e) { return e ? e->c_n : 0; }
const te_conflict_t *te_conflict_at(const txnengine_t *e, uint64_t i) {
    if (!e || i >= e->c_n) return NULL;
    return &e->crec[i];
}

int te_conflict_get(const txnengine_t *e, uint64_t i,
                    uint32_t *newcomer, uint32_t *peer, uint32_t *key,
                    uint32_t *phase, uint64_t *seq) {
    const te_conflict_t *c = te_conflict_at(e, i);
    if (!c) return -1;
    if (newcomer) *newcomer = c->newcomer;
    if (peer) *peer = c->peer;
    if (key) *key = c->key;
    if (phase) *phase = c->phase;
    if (seq) *seq = c->seq;
    return 0;
}

uint64_t te_write_total(const txnengine_t *e) { return e ? e->w_n : 0; }
const te_write_rec_t *te_write_at(const txnengine_t *e, uint64_t i) {
    if (!e || i >= e->w_n) return NULL;
    return &e->wrec[i];
}

int te_write_get(const txnengine_t *e, uint64_t i,
                 uint32_t *txn, uint32_t *key, uint32_t *seq) {
    const te_write_rec_t *w = te_write_at(e, i);
    if (!w) return -1;
    if (txn) *txn = w->txn;
    if (key) *key = w->key;
    if (seq) *seq = w->seq;
    return 0;
}
