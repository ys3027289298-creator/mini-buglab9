/*
 * 基线驱动：用与修复版验收完全相同的流量模型（cap=16、H=4、20 万操作、
 * 同一种子与 xorshift RNG）驱动【原始缺陷版】dcache_orig，输出可对比的
 * BASELINE_* 行。仅用于前后对照，不参与修复版的通过判定。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "dcache_orig.h"

typedef struct { uint64_t s; } rng_t;
static uint64_t rng_next(rng_t *r) {
    uint64_t x = r->s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    r->s = x;
    return x * 0x2545F4914F6CDD1DULL;
}
static void wkey(char *b, size_t n, uint32_t k) { snprintf(b, n, "/w/w%07u", k); }
static void skey(char *b, size_t n, uint64_t seq) { snprintf(b, n, "/s/f%08llu", (unsigned long long)seq); }
static void k200k(char *b, size_t n, uint64_t i) { snprintf(b, n, "/stream200k/%08llu", (unsigned long long)i); }

static int present(dctab_t *t, const char *k) { int ino; return dc_lookup(t, k, &ino); }

int main(void) {
    /* Part 1：缺陷报告原场景（cap16：f0..f15 装满，f0..f3 查 5 次，再加 f16..f19） */
    dctab_t t;
    dc_init(&t);
    char nm[32];
    for (int i = 0; i < 16; ++i) { snprintf(nm, sizeof nm, "f%d", i); dc_add(&t, nm, i); }
    for (int round = 0; round < 5; ++round)
        for (int i = 0; i < 4; ++i) { snprintf(nm, sizeof nm, "f%d", i); int ino; dc_lookup(&t, nm, &ino); }
    for (int i = 16; i < 20; ++i) { snprintf(nm, sizeof nm, "f%d", i); dc_add(&t, nm, i); }

    int hot = 0, mid = 0, victims = 0, newly = 0, f15 = 0;
    for (int i = 0; i < 4; ++i) { snprintf(nm, sizeof nm, "f%d", i); hot += present(&t, nm); }
    for (int i = 8; i < 15; ++i) { snprintf(nm, sizeof nm, "f%d", i); mid += present(&t, nm); }
    snprintf(nm, sizeof nm, "f15"); f15 = present(&t, nm);
    for (int i = 4; i < 8; ++i) { snprintf(nm, sizeof nm, "f%d", i); victims += present(&t, nm); }
    for (int i = 16; i < 20; ++i) { snprintf(nm, sizeof nm, "f%d", i); newly += present(&t, nm); }
    printf("BASELINE_SCENARIO hot_f0_f3_alive=%d/4 middle_f8_f14_alive=%d/7 f15_alive=%d "
           "untouched_f4_f7_alive=%d/4 new_f16_f19_visible=%d/4\n",
           hot, mid, f15, victims, newly);

    /* Part 2：与修复版 T4 cap=16 相同的 20 万混合负载，外部统计命中率 */
    dctab_t s;
    dc_init(&s);
    char key[40];
    for (uint32_t k = 0; k < 16; ++k) { wkey(key, sizeof key, k); dc_add(&s, key, (int)k); }
    for (int round = 0; round < 8; ++round)
        for (uint32_t k = 0; k < 4; ++k) { wkey(key, sizeof key, k); int ino; dc_lookup(&s, key, &ino); }
    rng_t rng = { 0xDCAFE123ULL ^ 16u };
    uint64_t seq = 0, lookups = 0, hits = 0;
    for (uint64_t i = 0; i < 200000; ++i) {
        uint32_t r = (uint32_t)(rng_next(&rng) % 100u);
        int ino = 0;
        if (r < 70) {
            uint32_t k = (uint32_t)(rng_next(&rng) % 4u);
            wkey(key, sizeof key, k);
            lookups++; if (dc_lookup(&s, key, &ino)) hits++; else dc_add(&s, key, (int)k);
        } else if (r < 90) {
            uint32_t k = 4u + (uint32_t)(rng_next(&rng) % 12u);
            wkey(key, sizeof key, k);
            lookups++; if (dc_lookup(&s, key, &ino)) hits++; else dc_add(&s, key, (int)k);
        } else {
            skey(key, sizeof key, seq++);
            dc_add(&s, key, (int)(seq & 0x7fffffffU));
        }
    }
    printf("BASELINE_STRESS cap=16 ops=200000 lookups=%llu hits=%llu hit_rate=%.4f\n",
           (unsigned long long)lookups, (unsigned long long)hits, (double)hits / (double)lookups);

    /* Part 3：连续 20 万条加入后，最后 16 条（最近加入）还剩几条 */
    dctab_t z;
    dc_init(&z);
    for (uint64_t i = 0; i < 200000; ++i) { k200k(key, sizeof key, i); dc_add(&z, key, (int)i); }
    int last = 0;
    for (uint64_t i = 199984; i < 200000; ++i) { k200k(key, sizeof key, i); last += present(&z, key); }
    k200k(key, sizeof key, 0);
    int first = present(&z, key);
    printf("BASELINE_STREAM200K cap=16 last16_present=%d/16 first_key_i0_present=%d\n", last, first);
    return 0;
}
