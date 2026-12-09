/* consread 验收测试共用的小工具：检查计数、计时、确定性随机与取值模型。 */
#ifndef CR_TEST_UTIL_H
#define CR_TEST_UTIL_H

#include <stdint.h>
#include <stdio.h>
#include <time.h>

static int g_cr_checks = 0;
static int g_cr_failures = 0;

#define CR_CHECK(cond, msg) do { \
    g_cr_checks++; \
    if (!(cond)) { \
        g_cr_failures++; \
        printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
    } \
} while (0)

static inline uint64_t cr_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* xorshift32 确定性随机。 */
typedef struct { uint32_t s; } cr_rng_t;
static inline uint32_t cr_rng_next(cr_rng_t *r) {
    uint32_t x = r->s ? r->s : 0x9e3779b9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    r->s = x;
    return x;
}

/* 单键 1..N 版本的双射取值模型：奇数乘子在 uint32 上是置换，
 * 所以 1..1,000,000 个版本得到互不相同的 int（含负数值）。 */
static inline int cr_model_ver(unsigned ver) {
    return (int)((uint32_t)ver * 2654435761u + 0x9e3779b9u);
}

/* 多键网格的确定性取值（配合影子历史数组使用）。 */
static inline int cr_model_kv(int key, unsigned ver) {
    uint32_t h = (uint32_t)(unsigned)key * 2246822519u;
    h ^= (uint32_t)ver * 3266489917u + 0x9e3779b9u;
    h ^= h >> 15;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    return (int)h;
}

static inline int cr_report_summary(const char *suite) {
    printf("%s: checks=%d failures=%d\n", suite, g_cr_checks, g_cr_failures);
    if (g_cr_failures != 0) {
        printf("%s: FAILED\n", suite);
        return 1;
    }
    printf("%s: ALL CHECKS PASSED\n", suite);
    return 0;
}

#endif /* CR_TEST_UTIL_H */
