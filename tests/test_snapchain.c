#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "snapchain.h"

static int fails;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fails++; \
        printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); putchar('\n'); } \
} while (0)

static unsigned rng = 0x9e3779b9U;
static unsigned rnd(void) { /* xorshift32 */
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng;
}

/* 写入历史模型：每个键一条 (seq,val) 数组，用来对照随机读 */
typedef struct { int *seq, *val, len, cap; } model_t;
static void model_put(model_t *m, int seq, int val) {
    if (m->len == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 4;
        m->seq = realloc(m->seq, (size_t)m->cap * sizeof *m->seq);
        m->val = realloc(m->val, (size_t)m->cap * sizeof *m->val);
        if (!m->seq || !m->val) { fprintf(stderr, "oom\n"); exit(2); }
    }
    m->seq[m->len] = seq; m->val[m->len] = val; m->len++;
}
static int model_at(const model_t *m, int seq, int *val) {
    int lo = 0, hi = m->len;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (m->seq[mid] <= seq) lo = mid + 1; else hi = mid;
    }
    if (!lo) return 0;
    *val = m->val[lo - 1];
    return 1;
}

/* 标准 1、2：按序号取到的是那个序号当时的值；同键写三次，三个序号各取各自的值 */
static void test_basic(void) {
    sct_t t; sc_init(&t);
    int s1 = sc_put(&t, 7, 10);
    int s2 = sc_put(&t, 8, 88);   /* 别的键插在中间 */
    int s3 = sc_put(&t, 7, 20);
    int s4 = sc_put(&t, 7, 30);
    CHECK(s1 == 1 && s2 == 2 && s3 == 3 && s4 == 4,
          "seq not continuous: %d %d %d %d", s1, s2, s3, s4);
    int v = 0;
    CHECK(sc_at(&t, 7, 1, &v) && v == 10, "k7@1=%d want 10", v);
    CHECK(sc_at(&t, 7, 2, &v) && v == 10, "k7@2=%d want 10 (当时的值)", v);
    CHECK(sc_at(&t, 7, 3, &v) && v == 20, "k7@3=%d want 20", v);
    CHECK(sc_at(&t, 7, 4, &v) && v == 30, "k7@4=%d want 30", v);
    CHECK(sc_at(&t, 8, 1, &v) == 0, "k8@1 should not exist");
    CHECK(sc_at(&t, 8, 2, &v) && v == 88, "k8@2=%d want 88", v);
    /* 标准 3：不存在的序号取不到 */
    CHECK(sc_at(&t, 7, 0, &v) == 0, "seq 0 should not exist");
    CHECK(sc_at(&t, 7, -3, &v) == 0, "negative seq should not exist");
    CHECK(sc_at(&t, 7, 5, &v) == 0, "seq 5 > max should not exist");
    CHECK(sc_at(&t, 999, 1, &v) == 0, "unknown key should not exist");
    sc_free(&t);
}

/* 标准 4：分裂之后序号仍然连续，且每个序号仍取到当时的值 */
static void test_split(void) {
    enum { N = 3 * SC_BLK + 1 }; /* 跨三次分裂 */
    sct_t t; sc_init(&t);
    for (int i = 1; i <= N; i++) {
        int s = sc_put(&t, 1, i * 11);
        CHECK(s == i, "after split seq %d, want %d", s, i);
    }
    int v = 0, bad = 0;
    for (int s = 1; s <= N; s++)
        if (!sc_at(&t, 1, s, &v) || v != s * 11) bad++;
    CHECK(bad == 0, "%d/%d reads wrong across splits", bad, N);
    CHECK(sc_at(&t, 1, N + 1, &v) == 0, "seq past end should not exist");
    sc_free(&t);
}

/* 标准 8：键数从一改到两万，每一档都满足标准 1、2 */
static void test_key_tiers(void) {
    enum { K = 20000 };
    sct_t t; sc_init(&t);
    int v = 0, bad = 0;
    for (int k = 1; k <= K; k++) {
        int s1 = sc_put(&t, k, k);
        int s2 = sc_put(&t, k, k + 100000);
        int s3 = sc_put(&t, k, k + 200000);
        if (!(sc_at(&t, k, s1, &v) && v == k)) bad++;
        if (!(sc_at(&t, k, s2, &v) && v == k + 100000)) bad++;
        if (!(sc_at(&t, k, s3, &v) && v == k + 200000)) bad++;
        if (sc_at(&t, k, s1 - 1, &v)) bad++; /* 该键在此序号前没有版本 */
        if (k > 1) { /* 抽查旧键在新序号档下仍取到它当时最后的值 */
            if (!(sc_at(&t, 1, s3, &v) && v == 1 + 200000)) bad++;
        }
    }
    CHECK(bad == 0, "%d key-tier checks failed", bad);
    sc_free(&t);
}

/* 标准 5、6、7：序号从一改到一百万一，每一档满足标准 1~3；
 * 一百万次随机序号取值与写入历史全部对得上；单次取不超过 60ns */
static void test_stress(void) {
    enum { KEYS = 20000, N = 1000001, R = 1000000 };
    model_t *model = calloc(KEYS + 1, sizeof *model);
    if (!model) { fprintf(stderr, "oom\n"); exit(2); }
    sct_t t; sc_init(&t);
    int v = 0, bad = 0;
    for (int i = 1; i <= N; i++) { /* 每一档序号 */
        int key = 1 + (int)(rnd() % KEYS);
        int val = (int)rnd();
        int s = sc_put(&t, key, val);
        if (s != i) { bad++; continue; }            /* 序号必须连续 */
        model_put(&model[key], s, val);
        if (!(sc_at(&t, key, s, &v) && v == val)) bad++; /* 当档取当档值 */
        if (sc_at(&t, key, s + 1, &v)) bad++;            /* 下一序号还不存在 */
        if (sc_at(&t, key, 0, &v)) bad++;                /* 序号 0 不存在 */
    }
    CHECK(bad == 0, "%d per-tier checks failed", bad);

    int *qk = malloc(R * sizeof *qk), *qs = malloc(R * sizeof *qs);
    if (!qk || !qs) { fprintf(stderr, "oom\n"); exit(2); }
    for (int r = 0; r < R; r++) { /* 随机查询先备好，计时只计 sc_at */
        qk[r] = 1 + (int)(rnd() % KEYS);
        qs[r] = 1 + (int)(rnd() % N);
    }
    long long checksum = 0;
    double best = 1e18;
    for (int round = 0; round < 5; round++) { /* 多轮取最优，滤掉调度抖动 */
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int r = 0; r < R; r++) { /* 一百万次随机序号取值 */
            int got = 0;
            sc_at(&t, qk[r], qs[r], &got);
            checksum += got;
        }
        clock_gettime(CLOCK_MONOTONIC, &b);
        double ns = (double)(b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec);
        if (ns < best) best = ns;
    }
    double avg = best / R;
    for (int r = 0; r < R; r++) { /* 与写入历史对照（不计时） */
        int got = 0, ok = sc_at(&t, qk[r], qs[r], &got);
        int want = 0, mok = model_at(&model[qk[r]], qs[r], &want);
        if (ok != mok || (ok && got != want)) bad++;
    }
    free(qk); free(qs);
    printf("snapchain: %d random reads, best avg %.1f ns/read (limit 60), checksum %lld\n",
           R, avg, checksum);
    CHECK(bad == 0, "%d/%d random reads mismatch write history", bad, R);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    printf("snapchain: sanitizer build, 60ns check deferred to opt build\n");
#else
    CHECK(avg <= 60.0, "avg %.1f ns/read exceeds 60ns", avg);
#endif
    for (int k = 1; k <= KEYS; k++) { free(model[k].seq); free(model[k].val); }
    free(model);
    sc_free(&t);
}

int main(void) {
    test_basic();
    test_split();
    test_key_tiers();
    test_stress();
    if (fails) { printf("snapchain: %d FAILURES\n", fails); return 1; }
    printf("snapchain: all checks passed\n");
    return 0;
}
