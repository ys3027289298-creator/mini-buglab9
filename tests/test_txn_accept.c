/*
 * test_txn_accept.c —— txnconflict 修复的硬性验收（默认 make run 下以 ASan+UBSan 构建）。
 *
 * 覆盖：
 *   [1] 种子 API txnconflict 的题面最小复现与 R1-R4（并复刻旧缺陷谓词对照）；
 *   [2] 新引擎 txnengine 的四规则、状态机与冲突日志；
 *   [3] 一万事务压测格局（约三成事务含同键重复写），用独立预言机逐事务对账；
 *   [4] 纯自重复一万事务（旧 bug 的最大受害类）零冲突；
 *   [5] 事务数/键数档位（稀疏代表档；1..10000、1..20000 全密档由 tests/txn_tiers.c）。
 * 任何断言失败都让进程以非零码退出，可被 make / CI 门禁捕获。
 */
#include "txnconflict.h"
#include "txnengine.h"
#include "txn_tier_lib.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, ...)                                                            \
    do {                                                                            \
        g_checks++;                                                                 \
        if (!(cond)) {                                                              \
            g_failures++;                                                           \
            printf("  [FAIL] %s:%d: ", __FILE__, __LINE__);                         \
            printf(__VA_ARGS__);                                                    \
            printf("\n");                                                           \
        }                                                                           \
    } while (0)

/* 修复前 src/txnconflict.c 里的旧谓词（只比键、不比事务），用于对照证明复现。 */
static int legacy_buggy_conflict(const txtab_t *t) {
    for (int i = 0; i < t->n; i++)
        for (int j = 0; j < t->n; j++)
            if (i != j && t->r[i].key == t->r[j].key) return 1;
    return 0;
}

/* ---------------- [1] 种子 API ---------------- */

static void test_legacy_api(void) {
    printf("\n[1] 种子 API txnconflict（题面最小复现 + R1-R4）\n");

    txtab_t self;
    txn_init(&self);
    txn_write(&self, 1, 5);
    txn_write(&self, 1, 5);
    CHECK(legacy_buggy_conflict(&self) == 1,
          "旧缺陷谓词在“同事务同键两次写”上必须返回 1（证明题面复现）");
    CHECK(txn_conflict(&self, 1) == 0,
          "R1 同事务同键两次写：修复后 txn_conflict(1)=0");

    txtab_t cross;
    txn_init(&cross);
    txn_write(&cross, 1, 1);
    txn_write(&cross, 2, 1);
    CHECK(txn_conflict(&cross, 1) == 1, "R2 两事务写同键：查事务1 判冲突");
    CHECK(txn_conflict(&cross, 2) == 1, "R2 两事务写同键：查事务2 判冲突");

    txtab_t diff;
    txn_init(&diff);
    txn_write(&diff, 1, 1);
    txn_write(&diff, 2, 2);
    CHECK(txn_conflict(&diff, 1) == 0, "R3 两事务写不同键：事务1 无冲突");
    CHECK(txn_conflict(&diff, 2) == 0, "R3 两事务写不同键：事务2 无冲突");

    txtab_t committed;
    txn_init(&committed);
    txn_write(&committed, 1, 1);
    txn_commit(&committed, 1);
    txn_write(&committed, 2, 1);
    CHECK(txn_conflict(&committed, 2) == 1,
          "R4 已提交事务1 与新事务2 写同键：必须判出");
    CHECK(committed.r[0].commit == 1 && committed.r[1].commit == 0,
          "commit 标志只置已提交事务的记录");

    txtab_t third;
    txn_init(&third);
    txn_write(&third, 1, 1);
    txn_write(&third, 2, 2);
    txn_write(&third, 3, 1); /* 1 与 3 在键1 上冲突，事务2 只写键2 */
    CHECK(txn_conflict(&third, 2) == 0,
          "按事务口径：未参与冲突的第三方事务2 判定为无冲突");
    CHECK(txn_conflict(&third, 1) == 1 && txn_conflict(&third, 3) == 1,
          "键1 上的事务1/3 均判冲突");
}

/* ---------------- [2] 新引擎基本规则 ---------------- */

static void test_engine_basic(void) {
    printf("\n[2] txnengine 四规则、状态机与冲突日志\n");
    txnengine_t *e = te_new();
    CHECK(e != NULL, "te_new 成功");

    uint32_t peer = 999;
    int v = -1;
    CHECK(te_write(e, 1, 10, &peer, &v) == 0 && v == TE_VERDICT_CLEAN,
          "事务1 首写键10 = CLEAN");
    CHECK(te_write(e, 1, 10, &peer, &v) == 0 && v == TE_VERDICT_SELF,
          "事务1 再写键10 = SELF（R1）");
    CHECK(te_conflict_count(e) == 0, "自重复不产生冲突事件");

    CHECK(te_write(e, 2, 10, &peer, &v) == 1 &&
              v == TE_VERDICT_CONFLICT && peer == 1,
          "事务2 写键10 = CONFLICT，peer=先写者1（R2）");
    CHECK(te_write(e, 3, 20, &peer, &v) == 0 && v == TE_VERDICT_CLEAN,
          "事务3 写键20 = CLEAN");
    CHECK(te_write(e, 4, 21, &peer, &v) == 0 && v == TE_VERDICT_CLEAN,
          "事务4 写键21 = CLEAN");
    CHECK(te_pair_conflict(e, 3, 4) == 0, "R3 键20/21 不相交，pair(3,4)=0");
    CHECK(te_pair_conflict(e, 1, 2) == 1, "R2 键10 相交，pair(1,2)=1");

    CHECK(te_commit(e, 1) == 0, "先写者事务1 提交成功");
    CHECK(te_txn_status(e, 1) == TE_TXN_COMMITTED, "事务1 = committed");

    CHECK(te_write(e, 5, 10, &peer, &v) == 1 && peer == 1,
          "R4 新事务5 写已提交事务1 的键10 仍判 CONFLICT");
    CHECK(te_commit(e, 2) == 1, "写入路径被判冲突的事务2 提交被拒");
    CHECK(te_commit(e, 5) == 1, "事务5 提交被拒");
    CHECK(te_txn_status(e, 2) == TE_TXN_CONFLICT, "事务2 状态 = conflict");
    CHECK(te_abort(e, 3) == 0 && te_txn_status(e, 3) == TE_TXN_ABORTED,
          "事务3 中止成功");

    uint32_t nw = 0, pr = 0, ky = 0, ph = 0;
    uint64_t sq = 0;
    CHECK(te_conflict_get(e, 0, &nw, &pr, &ky, &ph, &sq) == 0 &&
              nw == 2 && pr == 1 && ky == 10 && ph == 0 && sq == 1,
          "冲突日志第1条 = newcomer2/peer1/key10/phase write-path/seq1");
    CHECK(te_conflict_total(e) == 2, "冲突事件总数 = 2（事务2、事务5）");
    CHECK(te_self_write_count(e) == 1, "SELF 计数 = 1（仅事务1 的重复写）");
    CHECK(te_write_count(e) == 6, "写记录总数 = 6 次写调用");

    te_free(e);
}

/* ---------------- [3] 一万事务压测 + 独立预言机 ---------------- */

typedef struct { uint32_t s; } xorshift_t;
static uint32_t xrnd(xorshift_t *r) {
    uint32_t x = r->s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    r->s = x;
    return x;
}

#define STORY_N 10000u
#define STORY_KP 2000u

static void test_story_10k(void) {
    printf("\n[3] 一万事务压测格局（约30%% 含同键重复写）+ 预言机逐事务对账\n");
    txnengine_t *e = te_new();
    CHECK(e != NULL, "story engine 创建");

    /* 独立预言机：每个事务的不同键（每事务至多 2 个），以及每个键的
     * 不同写者事务数。不使用引擎内部结构。 */
    static uint32_t tkeys[STORY_N + 1][4];
    static uint8_t tkn[STORY_N + 1];
    static uint32_t owner_cnt[STORY_KP + 1];
    static uint8_t oracle_rel[STORY_N + 1];
    memset(tkn, 0, sizeof tkn);
    memset(owner_cnt, 0, sizeof owner_cnt);
    memset(oracle_rel, 0, sizeof oracle_rel);

    xorshift_t rng = { 20261210u };
    uint64_t self_calls = 0;
    uint32_t self_dup_txns = 0;
    uint64_t verdict_conflict = 0;

    for (uint32_t i = 1; i <= STORY_N; i++) {
        uint32_t k1 = xrnd(&rng) % STORY_KP + 1u;
        uint32_t peer = 0;
        int v = -1;
        int rc = te_write(e, i, k1, &peer, &v);
        CHECK(rc >= 0, "story 事务%u 首写不报错", i);
        if (v == TE_VERDICT_CONFLICT) verdict_conflict++;

        tkeys[i][tkn[i]++] = k1;
        owner_cnt[k1]++;

        /* 约 30% 事务把同一个键再写一次 —— 这正是旧缺陷误判的那一类。 */
        int has_dup = (xrnd(&rng) % 100u) < 30u;
        if (has_dup) {
            uint32_t p2 = 0;
            int v2 = -1;
            int rc2 = te_write(e, i, k1, &p2, &v2);
            CHECK(rc2 == 0 && v2 == TE_VERDICT_SELF,
                  "story 事务%u 的自重复写必须判 SELF", i);
            self_calls++;
            self_dup_txns++;
        }

        /* 约一半事务再写一个可能不同的键。 */
        if ((xrnd(&rng) & 1u) == 0u) {
            uint32_t k2 = xrnd(&rng) % STORY_KP + 1u;
            uint32_t p3 = 0;
            int v3 = -1;
            int rc3 = te_write(e, i, k2, &p3, &v3);
            CHECK(rc3 >= 0, "story 事务%u 第二键写不报错", i);
            if (v3 == TE_VERDICT_CONFLICT) verdict_conflict++;
            if (k2 != k1) {
                tkeys[i][tkn[i]++] = k2;
                owner_cnt[k2]++;
            } else {
                /* 抽到同键：对引擎而言这也是一次自重复写。 */
                self_calls++;
            }
        }
    }

    /* 预言机期望：每个键 w 个不同写者产生 w-1 个冲突事件。 */
    uint64_t expected_events = 0;
    uint32_t oracle_rel_total = 0;
    for (uint32_t k = 1; k <= STORY_KP; k++) {
        if (owner_cnt[k] >= 2) {
            expected_events += (uint64_t)owner_cnt[k] - 1u;
            for (uint32_t i = 1; i <= STORY_N; i++) {
                for (uint8_t j = 0; j < tkn[i]; j++) {
                    if (tkeys[i][j] == k) {
                        if (!oracle_rel[i]) oracle_rel_total++;
                        oracle_rel[i] = 1;
                        break;
                    }
                }
            }
        }
    }

    CHECK(te_self_write_count(e) == self_calls,
          "引擎 SELF 计数 %llu == 计划自重复次数 %llu",
          (unsigned long long)te_self_write_count(e),
          (unsigned long long)self_calls);
    CHECK(te_conflict_total(e) == expected_events,
          "冲突事件 %llu == 预言机 Σ(wk-1) %llu",
          (unsigned long long)te_conflict_total(e),
          (unsigned long long)expected_events);

    uint32_t rel_mismatch = 0;
    for (uint32_t i = 1; i <= STORY_N; i++) {
        int got = te_txn_relation_conflict(e, i);
        if ((int)oracle_rel[i] != got) {
            rel_mismatch++;
            if (rel_mismatch <= 5)
                printf("    对账不符: 事务%u oracle=%u engine=%d\n",
                       i, oracle_rel[i], got);
        }
    }
    CHECK(rel_mismatch == 0, "一万事务逐事务冲突关系与实际写集 100%% 相符（不符 %u）",
          rel_mismatch);

    uint64_t bad_events = 0;
    for (uint64_t k = 0; k < te_conflict_total(e); k++) {
        const te_conflict_t *c = te_conflict_at(e, k);
        if (!c || c->newcomer == c->peer ||
            !te_pair_conflict(e, c->newcomer, c->peer)) {
            bad_events++;
        }
    }
    CHECK(bad_events == 0, "全部冲突事件均为真实跨事务同键（异常事件 %llu）",
          (unsigned long long)bad_events);

    printf("    压测格局: 事务=%u 键池=%u 自重复事务=%u (%.1f%%) "
           "写调用=%llu SELF=%llu 冲突事件=%llu(判定返回冲突 %llu)\n",
           STORY_N, STORY_KP, self_dup_txns,
           100.0 * (double)self_dup_txns / (double)STORY_N,
           (unsigned long long)te_write_count(e),
           (unsigned long long)te_self_write_count(e),
           (unsigned long long)te_conflict_total(e),
           (unsigned long long)verdict_conflict);
    printf("    预言机: 期望事件=%llu 关系冲突事务=%u，逐事务对账不符=0\n",
           (unsigned long long)expected_events, oracle_rel_total);

    te_free(e);
}

/* ---------------- [4] 纯自重复一万事务（旧 bug 最大受害类） ---------------- */

static void test_self_only_10k(void) {
    printf("\n[4] 一万个事务各自把独占键写两次：旧谓词必错，新引擎必须零冲突\n");
    txnengine_t *e = te_new();
    for (uint32_t i = 1; i <= STORY_N; i++) {
        uint32_t key = 500000u + i; /* 每事务一个独占键 */
        uint32_t peer = 0;
        int v = -1;
        CHECK(te_write(e, i, key, &peer, &v) == 0 && v == TE_VERDICT_CLEAN,
              "self-only 事务%u 首写 CLEAN", i);
        CHECK(te_write(e, i, key, &peer, &v) == 0 && v == TE_VERDICT_SELF,
              "self-only 事务%u 次写 SELF", i);
    }
    CHECK(te_conflict_total(e) == 0, "一万自重复事务冲突事件必须为 0");
    CHECK(te_self_write_count(e) == STORY_N, "SELF 计数 = 10000");
    CHECK(te_key_count(e) == STORY_N, "键数 = 10000");
    uint32_t rel_bad = 0;
    for (uint32_t i = 1; i <= STORY_N; i++)
        if (te_txn_relation_conflict(e, i)) rel_bad++;
    CHECK(rel_bad == 0, "一万事务关系标志全部无冲突（异常 %u）", rel_bad);
    te_free(e);
}

/* ---------------- [5] 稀疏档位 ---------------- */

static void test_tiers_sparse(void) {
    printf("\n[5] 档位场景（稀疏代表档；1..10000 / 1..20000 全密档见 make tiers）\n");
    static const uint32_t ns[] = {
        1, 2, 3, 4, 5, 8, 16, 32, 64, 128, 256, 512,
        1024, 2048, 4096, 8192, 10000 };
    for (size_t i = 0; i < sizeof ns / sizeof ns[0]; i++) {
        char err[512];
        uint64_t ev = 0;
        int rc = tier_n_run(ns[i], &ev, err, sizeof err);
        CHECK(rc == 0, "N=%u 档前四条: %s", ns[i], rc ? err : "OK");
        if (rc) break;
    }
    static const uint32_t ks[] = {
        1, 2, 3, 4, 8, 16, 32, 64, 128, 256, 512,
        1024, 2048, 4096, 8192, 16384, 20000 };
    for (size_t i = 0; i < sizeof ks / sizeof ks[0]; i++) {
        char err[512];
        uint64_t ev = 0;
        int rc = tier_k_run(ks[i], &ev, err, sizeof err);
        CHECK(rc == 0, "K=%u 档前三条: %s", ks[i], rc ? err : "OK");
        if (rc) break;
    }
}

int main(void) {
    printf("== test_txn_accept: 事务自冲突修复验收（R1-R4 / 一万事务 / 档位） ==");
    test_legacy_api();
    test_engine_basic();
    test_story_10k();
    test_self_only_10k();
    test_tiers_sparse();
    printf("\n==== test_txn_accept: checks=%d failures=%d ====\n",
           g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
