#ifndef DC_WORKLOAD_H
#define DC_WORKLOAD_H

/*
 * dcache 判据验证共用的工作负载与计时工具（header-only）。
 * 被 tests/test_dcache_lru.c（正确性判据）和 tests/bench_dcache.c（性能判据）
 * 共同包含，保证两边跑的是同一套流量模型。
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "dcache.h"

/* xorshift64* 确定性伪随机 */
typedef struct { uint64_t s; } dc_rng_t;
static inline uint64_t dc_rng_next(dc_rng_t *r) {
    uint64_t x = r->s;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    r->s = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static inline uint64_t dc_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* 路径风格键，长度始终 <= 31 */
static inline void dcw_wkey(char *buf, size_t n, uint32_t k) {
    snprintf(buf, n, "/w/w%07u", k);          /* 预热宇宙：cap 个 */
}
static inline void dcw_hkey(char *buf, size_t n, uint32_t k) {
    snprintf(buf, n, "/hot/h%03u", k);        /* 热工作集，H <= 256 */
}
static inline void dcw_skey(char *buf, size_t n, uint64_t seq) {
    snprintf(buf, n, "/s/f%08llu", (unsigned long long)seq); /* 流式新键 */
}
static inline void dcw_bkey(char *buf, size_t n, uint32_t k) {
    snprintf(buf, n, "/base/b%07u", k);
}
static inline void dcw_k200k(char *buf, size_t n, uint64_t i) {
    snprintf(buf, n, "/stream200k/%08llu", (unsigned long long)i); /* 18 字符 */
}

typedef struct {
    uint64_t ops;       /* 混合压测操作数 */
    uint32_t cap;       /* 缓存容量 */
    uint32_t hot;       /* 热集大小 H */
    uint64_t seed;
} dcw_stress_cfg_t;

/*
 * 热工作集尺寸：取容量的 1/4，收敛到 [4, 64]。
 * 热集只占缓存一小部分且被 70% 流量持续访问，LRU 会把它们稳定保护在
 * 表头一侧；这与缺陷报告中“最早加入、刚被查过好几次的那几条”形态一致
 * （cap=16 时正是 f0..f3 四条）。
 */
static inline uint32_t dcw_hot_size(uint32_t cap) {
    uint32_t h = cap / 4;
    if (h < 4u) h = 4u;
    if (h > 64u) h = 64u;
    if (h > cap) h = cap;
    return h;
}

/*
 * 混合服务端路径流量（与缺陷报告同一形态）：
 *   预热阶段已把同一个常驻宇宙 w_0..w_{cap-1} 装满缓存，并把其中最早加入的
 *   H 个键 w_0..w_{H-1} 反复查询（= 刚被查过好几次的最老条目）。
 *   压测操作：
 *     70% 查热集 w_0..w_{H-1}（高浓度、持续触达，LRU 保护）；
 *     20% 查温集 w_H..w_{cap-1}（未命中按路径解析语义回填）；
 *     10% 连续加入全新流式键（制造淘汰压力）。
 * 正确 LRU 下热集始终驻留，命中率在容量 16..1_000_000 各档都 >= 0.85；
 * 伪 FIFO/槽位覆盖会让刚查过的老条目被流式键挤掉。
 */
static inline double dcw_stress(dctab_t *t, const dcw_stress_cfg_t *cfg) {
    dc_rng_t rng = { cfg->seed ? cfg->seed : 0x9e3779b97f4a7c15ULL };
    char key[40];
    uint64_t seq = 0;
    uint32_t H = cfg->hot;
    uint32_t cold = cfg->cap - H;
    if (cold == 0) cold = 1;
    for (uint64_t i = 0; i < cfg->ops; ++i) {
        uint32_t r = (uint32_t)(dc_rng_next(&rng) % 100u);
        int ino = 0;
        if (r < 70) {
            uint32_t k = (uint32_t)(dc_rng_next(&rng) % H);
            dcw_wkey(key, sizeof key, k);
            if (!dc_lookup(t, key, &ino)) dc_add(t, key, (int)k);
        } else if (r < 90) {
            uint32_t k = H + (uint32_t)(dc_rng_next(&rng) % cold);
            dcw_wkey(key, sizeof key, k);
            if (!dc_lookup(t, key, &ino)) dc_add(t, key, (int)k);
        } else {
            dcw_skey(key, sizeof key, seq++);
            dc_add(t, key, (int)(seq & 0x7fffffffU));
        }
    }
    return dc_hit_rate(t);
}

/* 微基准：对常驻键做 ops 次纯查询，返回平均纳秒/次 */
static inline double dcw_bench_lookup_ns(dctab_t *t, uint32_t nkeys, uint64_t ops,
                                        uint64_t *checksum) {
    char keys[256][32];
    for (uint32_t i = 0; i < nkeys; ++i)
        snprintf(keys[i], sizeof keys[i], "/k/k%03u", i); /* 10 字符 */
    for (uint32_t i = 0; i < nkeys; ++i) dc_add(t, keys[i], (int)i);
    /* 预热 */
    for (uint64_t i = 0; i < 200000; ++i) {
        int ino;
        dc_lookup(t, keys[i % nkeys], &ino);
    }
    uint64_t sink = 0;
    uint64_t t0 = dc_now_ns();
    for (uint64_t i = 0; i < ops; ++i) {
        int ino = 0;
        if (dc_lookup(t, keys[i % nkeys], &ino)) sink += (uint64_t)ino;
    }
    uint64_t t1 = dc_now_ns();
    if (checksum) *checksum = sink;
    return (double)(t1 - t0) / (double)ops;
}

/*
 * 微基准：ops 次加入。
 * evict=0：更新已存在的常驻键（upsert+触达）；
 * evict=1：表已满，每次加入全新键，稳态下每次都走 LRU 淘汰路径。
 */
static inline double dcw_bench_add_ns(dctab_t *t, uint32_t nkeys, uint64_t ops,
                                      int evict, uint64_t *checksum) {
    char keys[256][32];
    for (uint32_t i = 0; i < nkeys; ++i)
        snprintf(keys[i], sizeof keys[i], "/k/k%03u", i);
    for (uint32_t i = 0; i < nkeys; ++i) dc_add(t, keys[i], (int)i);
    uint64_t sink = 0;
    uint64_t seq = 0;
    /* 预热（淘汰路径先进入稳态） */
    for (uint64_t i = 0; i < 200000; ++i) {
        char k[32];
        if (evict) { snprintf(k, sizeof k, "/n/n%08llu", (unsigned long long)seq++); dc_add(t, k, 1); }
        else       { dc_add(t, keys[i % nkeys], 1); }
    }
    uint64_t t0 = dc_now_ns();
    for (uint64_t i = 0; i < ops; ++i) {
        if (evict) {
            char k[32];
            snprintf(k, sizeof k, "/n/n%08llu", (unsigned long long)seq++);
            sink += (uint64_t)dc_add(t, k, (int)(seq & 0x7fffffffU));
        } else {
            sink += (uint64_t)dc_add(t, keys[i % nkeys], (int)i);
        }
    }
    uint64_t t1 = dc_now_ns();
    if (checksum) *checksum = sink;
    return (double)(t1 - t0) / (double)ops;
}

#endif /* DC_WORKLOAD_H */
