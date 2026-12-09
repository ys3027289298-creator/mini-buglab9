#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "blkchk.h"

/* 参考实现：原始逐字节递推，作为等价性基准 */
static uint32_t ref_sum(const unsigned char *blk, int len) {
    uint32_t s = 0;
    for (int i = 0; i < len; i++)
        s = s * 131u + blk[i];
    return s;
}

static uint64_t rng_state;
static uint32_t rng_next(void) {
    uint64_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng_state = x;
    return (uint32_t)x;
}

static void put_le32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v);
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); failures++; } \
} while (0)

int main(void) {
    setbuf(stdout, NULL);

    /* 1. 快速路径与逐字节参考实现逐位等价（含各档长度、非 8 倍数尾部） */
    rng_state = 0x123456789abcdef0ULL;
    for (int len = 0; len <= 300; len++) {
        unsigned char buf[300];
        for (int i = 0; i < len; i++)
            buf[i] = (unsigned char)rng_next();
        CHECK(blk_sum(buf, len) == ref_sum(buf, len),
              "word-wise blk_sum must match byte-wise reference");
    }

    /* 2/3/4/7/8. 各档块长：写后校验通过；改任一字节必失败；
       含 len=4（纯校验值、零数据）与非 4 倍数长度 */
    int sizes[] = {4, 5, 6, 7, 8, 9, 11, 13, 15, 17, 31, 63, 64, 65,
                   127, 255, 256, 1000, 4096, 1 << 20};
    for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
        int len = sizes[k];
        unsigned char *blk = malloc((size_t)len);
        int data_len = len - 4;

        for (int i = 0; i < data_len; i++)
            blk[i] = (unsigned char)rng_next();
        uint32_t s = blk_sum(blk, data_len);
        put_le32(blk + data_len, s);

        CHECK(blk_verify(blk, len) == 1, "verify must pass after write");

        /* 改任一字节必须判坏：小块逐字节穷举，大块随机抽样 */
        int probes = data_len <= 4096 ? data_len : 200;
        for (int t = 0; t < probes; t++) {
            int i = (data_len <= 4096) ? t : (int)(rng_next() % (unsigned)data_len);
            blk[i] ^= 0x01;
            CHECK(blk_verify(blk, len) == 0,
                  "one data byte flipped must fail verification");
            blk[i] ^= 0x01;
        }
        /* 校验值自身每一个字节翻转也必须判坏（len>4 时） */
        for (int j = 0; j < 4; j++) {
            blk[data_len + j] ^= 0x01;
            CHECK(blk_verify(blk, len) == 0,
                  "one checksum byte flipped must fail verification");
            blk[data_len + j] ^= 0x01;
        }
        CHECK(blk_verify(blk, len) == 1, "verify must pass again after restore");
        free(blk);
    }

    /* 5. 一百万随机内容块：零误判（全部写后通过、翻转后失败） */
    enum { N = 1000000, LEN = 64 };
    unsigned char blk[LEN];
    int false_bad = 0, false_good = 0;
    for (int n = 0; n < N; n++) {
        for (int i = 0; i < LEN - 4; i++)
            blk[i] = (unsigned char)rng_next();
        put_le32(blk + LEN - 4, blk_sum(blk, LEN - 4));
        if (!blk_verify(blk, LEN))
            false_bad++;
        blk[rng_next() % (LEN - 4)] ^= (unsigned char)(1u << (rng_next() & 7));
        if (blk_verify(blk, LEN))
            false_good++;
    }
    CHECK(false_bad == 0, "1M random blocks: no false bad-block verdicts");
    CHECK(false_good == 0, "1M random blocks: no missed corruptions");

    /* 非法入参防御 */
    CHECK(blk_verify(NULL, 64) == 0, "NULL block must fail");
    unsigned char tiny[3] = {1, 2, 3};
    CHECK(blk_verify(tiny, 3) == 0, "len < 4 must fail");
    CHECK(blk_verify(tiny, 0) == 0, "len 0 must fail");

    /* 6. 性能：单次校验耗时（64B 代表块，热缓存） */
    for (int i = 0; i < LEN - 4; i++)
        blk[i] = (unsigned char)rng_next();
    put_le32(blk + LEN - 4, blk_sum(blk, LEN - 4));
    struct timespec a, b;
    int iters = 2000000;
    volatile uint32_t sink = 0;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < iters; i++)
        sink += blk_verify(blk, LEN);
    clock_gettime(CLOCK_MONOTONIC, &b);
    double ns = ((b.tv_sec - a.tv_sec) * 1e9 +
                 (b.tv_nsec - a.tv_nsec)) / iters;
    printf("blkchk: 1M blocks false_bad=%d false_good=%d, verify=%.1f ns/call (64B)\n",
           false_bad, false_good, ns);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_UNDEFINED__)
    printf("blkchk: timing limit skipped under sanitizer build\n");
#else
    CHECK(ns <= 200.0, "verify must complete within 200 ns");
#endif

    if (failures == 0) {
        printf("blkchk: ALL CHECKS PASSED\n");
        return 0;
    }
    printf("blkchk: %d CHECK(S) FAILED\n", failures);
    return 1;
}
