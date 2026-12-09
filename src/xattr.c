#include "xattr.h"
#include <string.h>
#include <stdint.h>

static uint64_t xa_hash(const char *s, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ ((uint64_t)n * 0x100000001B3ULL);
    size_t i = 0;
    /* 整字混合，末尾不足八字按剩余字节补齐后再混一次 */
    for (; n - i >= 8; i += 8) {
        uint64_t w;
        memcpy(&w, s + i, 8);
        h ^= w;
        h *= 0x9E3779B97F4A7C15ULL;
        h ^= h >> 32;
    }
    if (i < n) {
        uint64_t w = 0;
        memcpy(&w, s + i, n - i);
        h ^= w;
        h *= 0x9E3779B97F4A7C15ULL;
    }
    h ^= h >> 32;
    return h ? h : 1;
}

/* 返回名字长度；空名字或超过 64 字符返回 0，表示非法。 */
static size_t xa_namelen(const char *name) {
    if (!name) return 0;
    size_t n = strnlen(name, XA_MAXNAME + 1); /* 走 libc 的向量化扫描 */
    return n <= XA_MAXNAME ? n : 0;
}

void xa_init(xtab_t *t) {
    memset(t->e, 0, sizeof t->e);
    t->n = 0;
}

int xa_set(xtab_t *t, const char *name, int val) {
    size_t len = xa_namelen(name);
    if (len == 0) return 0;
    uint64_t h = xa_hash(name, len);
    size_t mask = XA_SLOTS - 1;
    size_t i = (size_t)h & mask;
    /* 线性探测；遇到同名就覆盖，遇到空槽就插入。 */
    for (size_t probe = 0; probe < XA_SLOTS; probe++) {
        xent_t *e = &t->e[i];
        if (!e->used) {
            e->hash = h;
            e->vlen = 4;
            e->val = val;
            memcpy(e->name, name, len + 1);
            e->used = 1;
            t->n++;
            return 1;
        }
        if (e->hash == h && !strcmp(e->name, name)) {
            e->val = val;
            return 1;
        }
        i = (i + 1) & mask;
    }
    return 0;
}

int xa_get(const xtab_t *t, const char *name, int *val) {
    size_t len = xa_namelen(name);
    if (len == 0) return 0;
    uint64_t h = xa_hash(name, len);
    size_t mask = XA_SLOTS - 1;
    size_t i = (size_t)h & mask;
    for (size_t probe = 0; probe < XA_SLOTS; probe++) {
        const xent_t *e = &t->e[i];
        if (!e->used) return 0;
        if (e->hash == h && !strcmp(e->name, name)) {
            if (val) *val = e->val;
            return 1;
        }
        i = (i + 1) & mask;
    }
    return 0;
}
