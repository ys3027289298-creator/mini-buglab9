#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "idxmerge.h"

/* ------------------------------------------------------------------ */
/* 参考实现：独立 oracle，用于校验 idx_merge 的合并结果。             */
/* ------------------------------------------------------------------ */
typedef struct { int key, off, gen; } ref_t;

static int ref_cmp(const void *pa, const void *pb) {
    const ref_t *x = pa, *y = pb;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    if (x->gen != y->gen) return x->gen > y->gen ? -1 : 1;
    return 0;
}

static int ref_merge(const ient_t *a, int na, const ient_t *b, int nb, ref_t *out) {
    ref_t *tmp = malloc(sizeof(ref_t) * (size_t)(na + nb));
    int n = 0;
    for (int i = 0; i < na; i++) { tmp[n].key = a[i].key; tmp[n].off = a[i].off; tmp[n].gen = a[i].gen; n++; }
    for (int j = 0; j < nb; j++) { tmp[n].key = b[j].key; tmp[n].off = b[j].off; tmp[n].gen = b[j].gen; n++; }
    qsort(tmp, (size_t)n, sizeof(ref_t), ref_cmp);
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (i > 0 && tmp[i].key == tmp[i - 1].key) continue; /* 保留 gen 最大的一条 */
        out[m].key = tmp[i].key; out[m].off = tmp[i].off; out[m].gen = tmp[i].gen; m++;
    }
    free(tmp);
    return m;
}

static int check_result(const char *tag,
                        const ient_t *a, int na, const ient_t *b, int nb,
                        const ient_t *out, int got, int want_n) {
    ref_t *ref = malloc(sizeof(ref_t) * (size_t)(na + nb + 1));
    int rn = ref_merge(a, na, b, nb, ref);
    int bad = 0;
    if (want_n >= 0 && got != want_n) { printf("%s: n=%d want %d\n", tag, got, want_n); bad = 1; }
    if (got != rn) { printf("%s: n=%d ref=%d (去重条数不符)\n", tag, got, rn); bad = 1; }
    for (int i = 0; i < got && i < rn; i++) {
        if (out[i].key != ref[i].key) { printf("%s: [%d] key=%d ref=%d (未升序)\n", tag, i, out[i].key, ref[i].key); bad = 1; break; }
        if (out[i].key != out[i].key) { bad = 1; }
        if (out[i].off != ref[i].off) { printf("%s: key=%d off=%d ref=%d (偏移不是新代)\n", tag, out[i].key, out[i].off, ref[i].off); bad = 1; break; }
        if (out[i].gen != ref[i].gen) { printf("%s: key=%d gen=%d ref=%d (代不对)\n", tag, out[i].key, out[i].gen, ref[i].gen); bad = 1; break; }
    }
    free(ref);
    return bad;
}

/* ------------------------------------------------------------------ */
static int test_basic_example(void) {
    ient_t a[2] = {{1, 10, 1}, {2, 20, 1}};
    ient_t b[2] = {{1, 99, 2}, {3, 30, 2}};
    ient_t out[8];
    int n = idx_merge(a, 2, b, 2, out, 8);
    printf("idxmerge: n=%d off1=%d (expect 99 from gen 2)\n", n, out[0].off);
    if (n != 3 || out[0].off != 99 || out[1].key != 2 || out[1].off != 20 || out[2].key != 3)
        return 1;
    return check_result("basic", a, 2, b, 2, out, n, 3);
}

/* 段内同键重复 + 空段 + 容量边界。 */
static int test_edges(void) {
    int bad = 0;
    {   /* 段内重复键，取新代 */
        ient_t a[3] = {{1, 10, 1}, {1, 20, 2}, {2, 30, 3}};
        ient_t b[2] = {{1, 50, 1}, {3, 40, 2}};
        ient_t out[8];
        int n = idx_merge(a, 3, b, 2, out, 8);
        if (n != 3 || out[0].key != 1 || out[0].off != 20 || out[1].key != 2 || out[2].key != 3) {
            printf("edges: 段内重复键合并错误 n=%d\n", n); bad = 1;
        }
        bad |= check_result("edges-dup", a, 3, b, 2, out, n, 3);
    }
    {   /* 空参数 */
        ient_t a[2] = {{1, 10, 1}, {2, 20, 1}};
        ient_t out[8];
        int n = idx_merge(a, 2, NULL, 0, out, 8);
        if (n != 2 || out[0].key != 1 || out[1].key != 2) { printf("edges: 空 b 错误\n"); bad = 1; }
        n = idx_merge(NULL, 0, a, 2, out, 8);
        if (n != 2 || out[0].key != 1 || out[1].key != 2) { printf("edges: 空 a 错误\n"); bad = 1; }
        n = idx_merge(NULL, 0, NULL, 0, out, 8);
        if (n != 0) { printf("edges: 双空错误\n"); bad = 1; }
    }
    {   /* 容量不足不得越界（asan 下越界会直接报错） */
        ient_t a[4] = {{1, 1, 1}, {2, 2, 1}, {3, 3, 1}, {4, 4, 1}};
        ient_t b[4] = {{5, 5, 2}, {6, 6, 2}, {7, 7, 2}, {8, 8, 2}};
        ient_t out[5];
        int n = idx_merge(a, 4, b, 4, out, 0);
        if (n != 0) { printf("edges: cap=0 返回 %d\n", n); bad = 1; }
        n = idx_merge(a, 4, b, 4, out, 5);
        if (n != 5) { printf("edges: cap=5 返回 %d\n", n); bad = 1; }
        /* cap=5 同时校验没有写第 6 条 */
    }
    return bad;
}

/* 两段键重叠比例 10%..90% 档位：新代取新偏移、非重叠键保留、升序、条数。 */
static int test_overlap_levels(void) {
    const int K = 1000;
    ient_t *a = malloc(sizeof(ient_t) * (size_t)K);
    ient_t *b = malloc(sizeof(ient_t) * (size_t)K * 2);
    ient_t *out = malloc(sizeof(ient_t) * (size_t)K * 3);
    int bad = 0;
    for (int pct = 10; pct <= 90; pct += 10) {
        int o = K * pct / 100;                 /* 重叠键数 */
        for (int k = 0; k < K; k++) { a[k].key = k; a[k].off = k; a[k].gen = 1; }
        int nb = 0;
        for (int k = 0; k < o; k++) { b[nb].key = k; b[nb].off = 100000 + k; b[nb].gen = 2; nb++; }          /* 重叠 */
        for (int k = K; k < K + o; k++) { b[nb].key = k; b[nb].off = 200000 + k; b[nb].gen = 2; nb++; }      /* 新键 */
        int n = idx_merge(a, K, b, nb, out, K * 3);
        int want = K + o;
        if (n != want) { printf("overlap %d%%: n=%d want=%d\n", pct, n, want); bad = 1; }
        for (int i = 0; i < n; i++) {
            if (i > 0 && out[i].key <= out[i - 1].key) { printf("overlap %d%%: 未升序 key=%d\n", pct, out[i].key); bad = 1; break; }
            if (out[i].key < o) {
                if (out[i].off != 100000 + out[i].key || out[i].gen != 2) { printf("overlap %d%%: key=%d 未取新代\n", pct, out[i].key); bad = 1; break; }
            } else if (out[i].key < K) {
                if (out[i].off != out[i].key || out[i].gen != 1) { printf("overlap %d%%: key=%d 旧偏移丢失\n", pct, out[i].key); bad = 1; break; }
            } else {
                if (out[i].off != 200000 + out[i].key || out[i].gen != 2) { printf("overlap %d%%: 新键 %d 错误\n", pct, out[i].key); bad = 1; break; }
            }
        }
        bad |= check_result("overlap", a, K, b, nb, out, n, want);
    }
    free(a); free(b); free(out);
    return bad;
}

/* 段数 2..1024 逐档：级联合并，校验前四条性质。 */
static int test_segment_levels(void) {
    #define POOL 16
    ient_t seg[1024][POOL];
    ient_t bufA[POOL], bufB[POOL];
    int na_tab[1024];
    int bad = 0;
    for (int S = 2; S <= 1024; S++) {
        /* 每段覆盖约 3/4 的键，使相邻段有重叠；gen 随段号增大 */
        for (int s = 0; s < S; s++) {
            int n = 0;
            for (int k = 0; k < POOL; k++) {
                if ((k + s) % 4 == 3) continue;
                seg[s][n].key = k; seg[s][n].off = s * 1000 + k; seg[s][n].gen = s + 1; n++;
            }
            na_tab[s] = n;
        }
        memcpy(bufA, seg[0], sizeof(ient_t) * (size_t)na_tab[0]);
        int na = na_tab[0];
        for (int s = 1; s < S; s++) {
            int nb = idx_merge(bufA, na, seg[s], na_tab[s], bufB, POOL);
            memcpy(bufA, bufB, sizeof(ient_t) * (size_t)nb);
            na = nb;
        }
        /* 期望：每个键取覆盖它的最大段号；条数 = 被任一段覆盖的键数 */
        int want = 0, latest[POOL];
        for (int k = 0; k < POOL; k++) latest[k] = -1;
        for (int s = 0; s < S; s++)
            for (int i = 0; i < na_tab[s]; i++) latest[seg[s][i].key] = s;
        for (int k = 0; k < POOL; k++) if (latest[k] >= 0) want++;
        if (na != want) { printf("seg %d: n=%d want=%d\n", S, na, want); bad = 1; continue; }
        for (int i = 0; i < na; i++) {
            int k = bufA[i].key;
            if (i > 0 && k <= bufA[i - 1].key) { printf("seg %d: 未升序\n", S); bad = 1; break; }
            if (latest[k] < 0) { printf("seg %d: 多出键 %d\n", S, k); bad = 1; break; }
            if (bufA[i].off != latest[k] * 1000 + k || bufA[i].gen != latest[k] + 1) {
                printf("seg %d: key=%d 偏移/代不是最新段 (off=%d want=%d)\n", S, k, bufA[i].off, latest[k] * 1000 + k);
                bad = 1; break;
            }
        }
    }
    return bad;
}

/* 同一输入重复合并 1 万次结果不变；结果自合并（幂等）1 万次结果不变。 */
static int test_stability(void) {
    ient_t a[16], b[16], out[32], first[32], acc[32];
    for (int i = 0; i < 16; i++) { a[i].key = i * 2;     a[i].off = i;          a[i].gen = 1; }
    for (int i = 0; i < 16; i++) { b[i].key = i * 2 + 1; b[i].off = 1000 + i;   b[i].gen = 2; }
    /* 制造一半重叠：b 覆盖 0,2,4,... 的前 8 个偶数键，新代 */
    for (int i = 0; i < 8; i++) b[i].key = i * 2;
    int n0 = idx_merge(a, 16, b, 16, first, 32);
    memcpy(acc, first, sizeof(ient_t) * (size_t)n0);
    int bad = 0;
    for (int t = 0; t < 10000; t++) {
        int n = idx_merge(a, 16, b, 16, out, 32);
        if (n != n0 || memcmp(out, first, sizeof(ient_t) * (size_t)n) != 0) {
            printf("stability: 第 %d 次同输入结果变化\n", t); bad = 1; break;
        }
    }
    for (int t = 0; t < 10000; t++) {
        int n = idx_merge(acc, n0, acc, n0, out, 32);
        if (n != n0 || memcmp(out, acc, sizeof(ient_t) * (size_t)n) != 0) {
            printf("stability: 第 %d 次自合并结果变化\n", t); bad = 1; break;
        }
        memcpy(acc, out, sizeof(ient_t) * (size_t)n);
    }
    return bad;
}

/* 单次合并耗时 ≤ 80ns（sanitizer 构建下计时不可信，仅打印观测值）。 */
static int test_speed(void) {
    enum { N = 16, ROUNDS = 21, ITERS = 200000 };
    ient_t a[N], b[N], out[2 * N];
    for (int i = 0; i < N; i++) { a[i].key = i * 2;      a[i].off = i;        a[i].gen = 1; }
    for (int i = 0; i < N; i++) { b[i].key = i * 2 + 8;  b[i].off = 100 + i;  b[i].gen = 2; } /* 一半重叠 */
    double best = 1e30;
    int sink = 0;
    for (int r = 0; r < ROUNDS; r++) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int t = 0; t < ITERS; t++) sink += idx_merge(a, N, b, N, out, 2 * N);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ns = ((double)(t1.tv_sec - t0.tv_sec) * 1e9 + (double)(t1.tv_nsec - t0.tv_nsec)) / ITERS;
        if (ns < best) best = ns;
    }
    printf("speed: %.2f ns/merge (%d entries each) sink=%d\n", best, N, sink);
#if !defined(__OPTIMIZE__) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    /* 未开优化或被 sanitizer 拖慢时，实测值不代表发布性能，只打印不判定 */
    printf("speed: debug/sanitizer build, 不判定 80ns 门限\n");
    return 0;
#else
    if (best > 80.0) { printf("speed: %.2f ns > 80ns\n", best); return 1; }
    return 0;
#endif
}

int main(void) {
    int bad = 0;
    bad |= test_basic_example();
    bad |= test_edges();
    bad |= test_overlap_levels();
    bad |= test_segment_levels();
    bad |= test_stability();
    bad |= test_speed();
    printf("idxmerge: %s\n", bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}
