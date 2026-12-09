/*
 * test_mc_stress.c — 条款 6（一万次申请失败率 <= 10%）与开篇故障复现。
 *
 * 两个阶段，均为 10000 次申请、N=4096（初始约 38.7% 空闲、79~631 个
 * 长度 1..4 的碎洞，失败时平均空闲约四成）：
 *
 *   fixed  ：受控序列。每轮按确定性分布取大小——70% 为 1..4 的小申请
 *            （能落入现有碎洞），30% 为 5..32 的大块（超过最大碎洞）。
 *            成功的申请立即释放，布局在每轮后复原，因此 raw 模式的
 *            失败率严格等于大块占比（约三成），精确复现“失败率三成、
 *            而总量还有四成空着”；managed（auto-compact）在第一次大块
 *            失败时整理一次，此后空闲恒为一段连续空间，失败率为 0。
 *
 *   churn  ：动态混合负载（每轮随机释放 0..2 个 churn 句柄 + 有界工作集
 *            淘汰），检验持续碎片 churn 下托管策略仍满足 <=10%。
 *
 * 输出 MC_STRESS_RESULT 机器可读行；任一托管阶段超标则退出码 1。
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include "mc_arena.h"
#include "mc_test_util.h"

#define ROUNDS   10000u
#define NBLK     4096u
#define BIG_PROB_NUM 300u   /* 千分比：30% 大块 */
#define SMALL_MAX 4u
#define BIG_MIN   5u
#define BIG_MAX   32u
#define LIVE_CAP 400u

static int g_verify_failures = 0;

typedef struct {
    uint32_t attempts;
    uint32_t failures;
    uint32_t frag_fail;
    uint32_t space_fail;
    uint64_t free_sum_at_fail;
    uint64_t compactions;
    uint64_t elapsed_ns;
} stress_result_t;

/* ------------------------------------------------------------------ */
/* 阶段一：受控的一万次序列（布局每轮复原，失败率由大小分布决定）       */
/* ------------------------------------------------------------------ */

static stress_result_t run_fixed(uint64_t seed, int auto_compact) {
    mca_arena_t *a = mca_arena_new(NBLK, 0);
    mca_arena_set_auto_compact(a, auto_compact);
    mc_frag_plan_t plan = mc_build_fragmented(a, NBLK, 0, seed);

    mc_rng_t rng = { seed ^ 0x5eed1234ULL };
    stress_result_t res = {0};
    uint64_t t0 = mca_now_ns();

    for (uint32_t i = 0; i < ROUNDS; i++) {
        uint32_t pick = (uint32_t)(mc_rng_next(&rng) % 1000);
        uint32_t n;
        if (pick < BIG_PROB_NUM)
            n = BIG_MIN + (uint32_t)(mc_rng_next(&rng) % (BIG_MAX - BIG_MIN + 1));
        else
            n = 1 + (uint32_t)(mc_rng_next(&rng) % SMALL_MAX);

        mca_stats_t st;
        mca_stats(a, &st);
        uint32_t free_before = st.free_blocks;

        uint64_t id = mca_alloc(a, n);
        res.attempts++;
        if (id) {
            /* 立即释放：把切出的段还给空闲表，布局复原（含合并）。 */
            mca_free(a, id);
        } else {
            res.failures++;
            res.free_sum_at_fail += free_before;
            if (free_before >= n) res.frag_fail++;
            else res.space_fail++;
        }
    }

    res.elapsed_ns = mca_now_ns() - t0;
    mca_stats_t st;
    mca_stats(a, &st);
    res.compactions = st.compaction_count;
    char verr[256] = {0};
    if (mca_verify(a, verr, sizeof verr) != 0) {
        printf("  [FAIL] mca_verify after fixed phase (%s): %s\n",
               auto_compact ? "managed" : "raw", verr);
        g_verify_failures++;
    }
    mca_arena_delete(a);
    (void)plan;
    return res;
}

/* ------------------------------------------------------------------ */
/* 阶段二：动态 churn                                                   */
/* ------------------------------------------------------------------ */

typedef struct { uint64_t *id; size_t n, cap; } idlist_t;
static void id_push(idlist_t *l, uint64_t id) {
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 64;
        l->id = (uint64_t *)realloc(l->id, l->cap * sizeof(uint64_t)); }
    l->id[l->n++] = id;
}
static uint64_t id_pop_random(idlist_t *l, mc_rng_t *r) {
    if (!l->n) return 0;
    size_t k = mc_rng_next(r) % l->n;
    uint64_t id = l->id[k];
    l->id[k] = l->id[l->n - 1];
    l->n--;
    return id;
}

static stress_result_t run_churn(uint64_t seed, int auto_compact) {
    mca_arena_t *a = mca_arena_new(NBLK, 0);
    mca_arena_set_auto_compact(a, auto_compact);
    mc_build_fragmented(a, NBLK, 0, seed);

    mc_rng_t rng = { seed ^ 0x5eed1234ULL };
    idlist_t live = {0};
    stress_result_t res = {0};
    uint64_t t0 = mca_now_ns();

    for (uint32_t i = 0; i < ROUNDS; i++) {
        uint32_t frees = (uint32_t)(mc_rng_next(&rng) % 3);
        for (uint32_t f = 0; f < frees; f++) {
            uint64_t id = id_pop_random(&live, &rng);
            if (id) mca_free(a, id);
        }
        while (live.n >= LIVE_CAP) {
            uint64_t old = live.id[0];
            mca_free(a, old);
            live.id[0] = live.id[live.n - 1];
            live.n--;
        }

        uint32_t n = 1 + (uint32_t)(mc_rng_next(&rng) % 24);
        mca_stats_t st;
        mca_stats(a, &st);
        uint32_t free_before = st.free_blocks;

        uint64_t id = mca_alloc(a, n);
        res.attempts++;
        if (id) id_push(&live, id);
        else {
            res.failures++;
            res.free_sum_at_fail += free_before;
            if (free_before >= n) res.frag_fail++;
            else res.space_fail++;
        }

        /* 每 1000 轮做一次全量不变量自检，尽早暴露合并/映射回归。 */
        if ((i + 1) % 1000 == 0) {
            char verr[256] = {0};
            if (mca_verify(a, verr, sizeof verr) != 0) {
                printf("  [FAIL] mca_verify at churn round %u (%s): %s\n",
                       i + 1, auto_compact ? "managed" : "raw", verr);
                g_verify_failures++;
            }
        }
    }

    res.elapsed_ns = mca_now_ns() - t0;
    mca_stats_t st;
    mca_stats(a, &st);
    res.compactions = st.compaction_count;
    char verr2[256] = {0};
    if (mca_verify(a, verr2, sizeof verr2) != 0) {
        printf("  [FAIL] mca_verify after churn phase (%s): %s\n",
               auto_compact ? "managed" : "raw", verr2);
        g_verify_failures++;
    }

    free(live.id);
    mca_arena_delete(a);
    return res;
}

static void print_result(const char *phase, const char *tag, const stress_result_t *r) {
    double rate = (double)r->failures / (double)r->attempts;
    double avg_free = r->failures ? (double)r->free_sum_at_fail / r->failures : 0.0;
    printf("MC_STRESS_RESULT phase=%s mode=%s attempts=%u failures=%u failure_rate=%.4f "
           "frag_fail=%u space_fail=%u avg_free_at_fail=%.1f (%.1f%% of N) "
           "compactions=%llu elapsed_ms=%.1f\n",
           phase, tag, r->attempts, r->failures, rate,
           r->frag_fail, r->space_fail, avg_free, 100.0 * avg_free / NBLK,
           (unsigned long long)r->compactions, r->elapsed_ns / 1e6);
}

int main(void) {
    int bad = 0;
    printf("== test_mc_stress: rounds=%u N=%u (fixed: 30%% big %u..%u, 70%% small 1..%u) ==\n",
           ROUNDS, NBLK, BIG_MIN, BIG_MAX, SMALL_MAX);

    stress_result_t fixed_raw = run_fixed(424242ULL, 0);
    print_result("fixed", "raw", &fixed_raw);
    stress_result_t fixed_man = run_fixed(424242ULL, 1);
    print_result("fixed", "managed", &fixed_man);

    stress_result_t churn_raw = run_churn(424242ULL, 0);
    print_result("churn", "raw", &churn_raw);
    stress_result_t churn_man = run_churn(424242ULL, 1);
    print_result("churn", "managed", &churn_man);

    double fixed_raw_rate = (double)fixed_raw.failures / fixed_raw.attempts;
    double fixed_man_rate = (double)fixed_man.failures / fixed_man.attempts;
    double churn_man_rate = (double)churn_man.failures / churn_man.attempts;
    double fixed_raw_avg_free = fixed_raw.failures
        ? (double)fixed_raw.free_sum_at_fail / fixed_raw.failures : 0.0;

    /* 叙事复现守卫：受控 raw 失败率应在三成附近（20%..40%），
     * 且失败几乎全是“总量够但无连续段”的碎片失败。 */
    if (fixed_raw_rate < 0.20 || fixed_raw_rate > 0.40) {
        printf("test_mc_stress: FAIL fixed raw rate %.2f%% not around 30%%\n",
               100.0 * fixed_raw_rate);
        bad = 1;
    }
    if (fixed_raw.frag_fail < fixed_raw.failures * 9 / 10) {
        printf("test_mc_stress: FAIL fixed raw failures are not predominantly fragmentation\n");
        bad = 1;
    }
    if (fixed_raw_avg_free < 0.30 * NBLK) {
        printf("test_mc_stress: FAIL avg free at failure %.0f below 40%%-ish narrative\n",
               fixed_raw_avg_free);
        bad = 1;
    }

    /* 条款 6：托管策略一万次申请失败率 <= 10%（两个阶段都要满足）。 */
    if (fixed_man_rate > 0.10) {
        printf("test_mc_stress: FAIL fixed managed rate %.2f%% > 10%%\n", 100.0 * fixed_man_rate);
        bad = 1;
    }
    if (churn_man_rate > 0.10) {
        printf("test_mc_stress: FAIL churn managed rate %.2f%% > 10%%\n", 100.0 * churn_man_rate);
        bad = 1;
    }
    if (g_verify_failures) {
        printf("test_mc_stress: FAIL %d invariant verification failure(s)\n", g_verify_failures);
        bad = 1;
    }

    if (bad) { printf("test_mc_stress: FAIL\n"); return 1; }
    printf("test_mc_stress: PASS fixed raw=%.1f%% (~30%% narrative, avg free %.1f%%) "
           "-> managed fixed=%.2f%% / churn=%.2f%% (both <= 10%%)\n",
           100.0 * fixed_raw_rate, 100.0 * fixed_raw_avg_free / NBLK,
           100.0 * fixed_man_rate, 100.0 * churn_man_rate);
    return 0;
}
