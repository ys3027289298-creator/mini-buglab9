#ifndef TXN_TIER_LIB_H
#define TXN_TIER_LIB_H

/*
 * txn_tier_lib.h —— 任务档位判据的确定性场景与断言（header-only）。
 *
 * 被两个程序共用，保证“快速 ASan 验收”和“-O2 全量密档扫描”测的是同一套场景：
 *   tests/test_txn_accept.c  ：稀疏档位 + 题面回归 + 一万事务预言机对账
 *   tests/txn_tiers.c        ：N=1..10000、K=1..20000 逐档全跑
 *
 * 每个档位内部都自带独立于引擎实现的期望（事件计数、写者数、对称 pair 关系、
 * 重复写结论），任何一条不符立即返回失败描述。
 */
#include "txnengine.h"

#include <stdio.h>
#include <string.h>

#define TIER_SHARED_KEY  7u
#define TIER_UNIQ_BASE   100000u

#define TIER_CHECK(cond, ...)                                                  \
    do {                                                                      \
        if (!(cond)) {                                                        \
            snprintf(err, errsz, __VA_ARGS__);                                \
            goto tier_fail;                                                   \
        }                                                                     \
    } while (0)

/* 一次写的精确期望：返回 0 符合，-1 已写 err。 */
static inline int tier_expect_write(txnengine_t *e, uint32_t txn, uint32_t key,
                                    int want_v, uint32_t want_peer,
                                    char *err, size_t errsz, const char *what) {
    uint32_t peer = 0xdeadbeefu;
    int v = -999;
    int rc = te_write(e, txn, key, &peer, &v);
    if (rc < 0) {
        snprintf(err, errsz, "%s: te_write 返回错误 rc=%d", what, rc);
        return -1;
    }
    int want_rc = (want_v == TE_VERDICT_CONFLICT) ? 1 : 0;
    if (rc != want_rc || v != want_v ||
        (want_v == TE_VERDICT_CONFLICT && peer != want_peer)) {
        snprintf(err, errsz,
                 "%s: 实际 rc=%d verdict=%d peer=%u；期望 rc=%d verdict=%d peer=%u",
                 what, rc, v, peer, want_rc, want_v, want_peer);
        return -1;
    }
    return 0;
}

/*
 * N 档：事务数 N（1..10000），验证前四条。
 * 布局：
 *   事务 1（锚点）两次写共享键 7（R1 自重复），随后提交（R4 已提交源）；
 *   事务 i=2..N：首次写键 7 -> 与锚点冲突（R2+R4，peer 恒为 1），
 *                再次写键 7 -> SELF（R1），
 *                写唯一键 100000+i -> CLEAN（R3 的不同键来源）。
 * 精确事件数 = N-1；SELF 次数 = N。
 */
static inline int tier_n_run(uint32_t N, uint64_t *events_out,
                             char *err, size_t errsz) {
    txnengine_t *e = te_new();
    if (!e) { snprintf(err, errsz, "te_new OOM"); return 1; }

    TIER_CHECK(tier_expect_write(e, 1, TIER_SHARED_KEY, TE_VERDICT_CLEAN, 0,
                                 err, errsz, "锚点首次写共享键") == 0,
               "锚点首次写应 CLEAN");
    TIER_CHECK(tier_expect_write(e, 1, TIER_SHARED_KEY, TE_VERDICT_SELF, 0,
                                 err, errsz, "锚点重复写共享键") == 0,
               "同一事务重复写应判 SELF（R1）");
    TIER_CHECK(te_commit(e, 1) == 0, "锚点提交应成功");
    TIER_CHECK(te_txn_status(e, 1) == TE_TXN_COMMITTED, "锚点状态应为 committed");

    for (uint32_t i = 2; i <= N; i++) {
        char what[96];
        snprintf(what, sizeof what, "事务%u首次写共享键7", i);
        TIER_CHECK(tier_expect_write(e, i, TIER_SHARED_KEY,
                                     TE_VERDICT_CONFLICT, 1,
                                     err, errsz, what) == 0,
                   "N=%u 事务%u 写键7应与已提交锚点冲突（R2/R4）", N, i);
        TIER_CHECK(te_txn_status(e, 1) == TE_TXN_COMMITTED,
                   "N=%u 锚点必须保持已提交（R4）", N);

        snprintf(what, sizeof what, "事务%u重复写共享键7", i);
        TIER_CHECK(tier_expect_write(e, i, TIER_SHARED_KEY, TE_VERDICT_SELF, 0,
                                     err, errsz, what) == 0,
                   "N=%u 事务%u 的第二次同键写必须是 SELF 而非新冲突（R1）", N, i);

        uint32_t uk = TIER_UNIQ_BASE + i;
        snprintf(what, sizeof what, "事务%u写唯一键%u", i, uk);
        TIER_CHECK(tier_expect_write(e, i, uk, TE_VERDICT_CLEAN, 0,
                                     err, errsz, what) == 0,
                   "N=%u 事务%u 写独占键应 CLEAN（R3）", N, i);

        TIER_CHECK(te_pair_conflict(e, 1, i) == 1,
                   "N=%u 锚点与事务%u 同写键7，pair 必须冲突（R2）", N, i);
        if (i >= 3) {
            TIER_CHECK(te_pair_conflict(e, 2, i) == 1,
                       "N=%u 事务2与事务%u 同写键7，pair 必须冲突（R2）", N, i);
        }
        TIER_CHECK(te_key_writer_count(e, uk) == 1,
                   "N=%u 唯一键%u 的写者数必须为 1（R3）", N, uk);
    }

    uint64_t ev = te_conflict_total(e);
    uint64_t want_ev = (N >= 2) ? (uint64_t)(N - 1) : 0;
    TIER_CHECK(ev == want_ev,
                "N=%u 冲突事件数 %llu != 期望 %llu", N,
                (unsigned long long)ev, (unsigned long long)want_ev);
    TIER_CHECK(te_self_write_count(e) == (uint64_t)N,
               "N=%u SELF 次数 %llu != N=%u", N,
               (unsigned long long)te_self_write_count(e), N);

    for (uint64_t k = 0; k < ev; k++) {
        const te_conflict_t *c = te_conflict_at(e, k);
        TIER_CHECK(c != NULL, "冲突日志越界");
        TIER_CHECK(c->newcomer != c->peer,
                   "N=%u 冲突事件 %llu 出现同事务自冲突", N, (unsigned long long)k);
        TIER_CHECK(te_pair_conflict(e, c->newcomer, c->peer) == 1,
                   "N=%u 冲突事件 %llu 的两端写集必须相交", N, (unsigned long long)k);
        TIER_CHECK(c->key == TIER_SHARED_KEY && c->peer == 1,
                   "N=%u 冲突事件内容应为 key=7 peer=1", N);
    }

    if (N >= 2) {
        TIER_CHECK(te_txn_relation_conflict(e, 1) == 1,
                   "N=%u 锚点在对端写入后应处于冲突关系中（对称）", N);
        for (uint32_t i = 2; i <= N; i++) {
            TIER_CHECK(te_txn_relation_conflict(e, i) == 1,
                       "N=%u 事务%u 关系标志应为冲突", N, i);
        }
        TIER_CHECK(te_commit(e, 2) == 1,
                   "N=%u 被判冲突的事务2提交必须被拒绝", N);
        TIER_CHECK(te_txn_status(e, 2) == TE_TXN_CONFLICT,
                   "N=%u 事务2状态应为 conflict", N);
        TIER_CHECK(te_commit(e, 1) == 0,
                   "N=%u 先写的锚点重复提交应幂等成功", N);
    } else {
        TIER_CHECK(te_txn_relation_conflict(e, 1) == 0,
                   "N=1 只有一个事务，不应有冲突关系");
        TIER_CHECK(te_commit(e, 1) == 0, "N=1 锚点提交应成功");
    }

    uint32_t probe_peer = 0;
    TIER_CHECK(te_judge(e, 0x7fffffffu, 0x40000000u, &probe_peer)
                   == TE_VERDICT_CLEAN,
               "不存在的键判定应为 CLEAN");

    if (events_out) *events_out = ev;
    te_free(e);
    return 0;

tier_fail:
    te_free(e);
    return 1;
}

/*
 * K 档：键数 K（1..20000），验证前三条。
 * 布局（恰好用满 K 个键 1..K，三个事务的写集构成分区+交叉）：
 *   A=事务1 写键 1..a（a=K/2），并重复写键1（R1）；
 *   C=事务3 写键 a+1..K（与 A 写集不相交 -> R3），并重复写其首键（R1）；
 *   B=事务2 写键1（与 A 或 C 冲突，R2）、K>=2 时再写键 a+1（与 C 冲突，R2），
 *           然后重复写键1（R1）。
 * 每一档都逐键核对写者数，并核对所有 pair 关系与精确事件/SELF 计数。
 */
static inline int tier_k_run(uint32_t K, uint64_t *events_out,
                             char *err, size_t errsz) {
    txnengine_t *e = te_new();
    if (!e) { snprintf(err, errsz, "te_new OOM"); return 1; }

    uint32_t a = K / 2;
    char what[96];

    for (uint32_t k = 1; k <= a; k++) {
        snprintf(what, sizeof what, "A写键%u", k);
        TIER_CHECK(tier_expect_write(e, 1, k, TE_VERDICT_CLEAN, 0,
                                     err, errsz, what) == 0,
                   "K=%u A 写键%u 应 CLEAN", K, k);
    }
    for (uint32_t k = a + 1; k <= K; k++) {
        snprintf(what, sizeof what, "C写键%u", k);
        TIER_CHECK(tier_expect_write(e, 3, k, TE_VERDICT_CLEAN, 0,
                                     err, errsz, what) == 0,
                   "K=%u C 写键%u 应 CLEAN", K, k);
    }

    uint64_t want_self = 0;
    if (a >= 1) {
        TIER_CHECK(tier_expect_write(e, 1, 1, TE_VERDICT_SELF, 0,
                                     err, errsz, "A重复写键1") == 0,
                   "K=%u A 重复写键1应 SELF（R1）", K);
        want_self++;
    }
    TIER_CHECK(tier_expect_write(e, 3, a + 1, TE_VERDICT_SELF, 0,
                                 err, errsz, "C重复写首键") == 0,
               "K=%u C 重复写键%u应 SELF（R1）", K, a + 1);
    want_self++;

    /* B 写键 1：K=1 时键1属于 C，否则属于 A。 */
    uint32_t peer_key1 = (a >= 1) ? 1u : 3u;
    TIER_CHECK(tier_expect_write(e, 2, 1, TE_VERDICT_CONFLICT, peer_key1,
                                 err, errsz, "B写键1") == 0,
               "K=%u B 写键1应与先写者%u冲突（R2）", K, peer_key1);

    uint64_t want_events;
    if (K >= 2) {
        TIER_CHECK(tier_expect_write(e, 2, a + 1, TE_VERDICT_CONFLICT, 3,
                                     err, errsz, "B写C分区键") == 0,
                   "K=%u B 写键%u应与 C=3 冲突（R2）", K, a + 1);
        TIER_CHECK(tier_expect_write(e, 2, 1, TE_VERDICT_SELF, 0,
                                     err, errsz, "B重复写键1") == 0,
                   "K=%u B 重复写键1应 SELF（R1）", K);
        want_self++;
        want_events = 2;
    } else {
        TIER_CHECK(tier_expect_write(e, 2, 1, TE_VERDICT_SELF, 0,
                                     err, errsz, "B重复写键1(K=1)") == 0,
                   "K=1 B 第二次写键1应 SELF（R1）");
        want_self++;
        want_events = 1;
    }

    TIER_CHECK(te_self_write_count(e) == want_self,
               "K=%u SELF 次数 %llu != 期望 %llu", K,
               (unsigned long long)te_self_write_count(e),
               (unsigned long long)want_self);
    uint64_t ev = te_conflict_total(e);
    TIER_CHECK(ev == want_events,
               "K=%u 冲突事件 %llu != 期望 %llu", K,
               (unsigned long long)ev, (unsigned long long)want_events);
    TIER_CHECK(te_key_count(e) == K,
               "K=%u 引擎键数 %u != K", K, te_key_count(e));

    /* 逐键核对写者数：只有两个交叉键各有 2 个写者，其余各 1。 */
    for (uint32_t k = 1; k <= K; k++) {
        uint32_t wc = te_key_writer_count(e, k);
        uint32_t want_wc;
        if (K == 1) want_wc = 2; /* 键1：C+B */
        else if (k == 1 || k == a + 1) want_wc = 2;
        else want_wc = 1;
        TIER_CHECK(wc == want_wc,
                   "K=%u 键%u 写者数 %u != %u", K, k, wc, want_wc);
    }

    /* R3 核心：A 与 C 的键分区不相交 -> 永远不冲突。 */
    TIER_CHECK(te_pair_conflict(e, 1, 3) == 0,
               "K=%u 写不同键的 A、C 不得冲突（R3）", K);
    TIER_CHECK(te_pair_conflict(e, 2, 2) == 0, "同事务 pair(a,a) 必须为 0（R1）");
    if (K >= 2) {
        TIER_CHECK(te_pair_conflict(e, 1, 2) == 1,
                   "K=%u A、B 同写键1必须冲突（R2）", K);
        TIER_CHECK(te_pair_conflict(e, 3, 2) == 1,
                   "K=%u C、B 同写键%u必须冲突（R2）", K, a + 1);
    } else {
        TIER_CHECK(te_pair_conflict(e, 3, 2) == 1,
                   "K=1 C、B 同写键1必须冲突（R2）");
        TIER_CHECK(te_pair_conflict(e, 1, 2) == 0,
                   "K=1 A 没有写任何键，A、B 不得冲突（R3）");
        TIER_CHECK(te_txn_key_count(e, 1) == 0, "K=1 A 键集应为空");
    }

    for (uint64_t k = 0; k < ev; k++) {
        const te_conflict_t *c = te_conflict_at(e, k);
        TIER_CHECK(c != NULL, "冲突日志越界");
        TIER_CHECK(c->newcomer != c->peer, "K=%u 存在自冲突事件", K);
        TIER_CHECK(te_pair_conflict(e, c->newcomer, c->peer) == 1,
                   "K=%u 事件 %llu 两端必须相交", K, (unsigned long long)k);
    }

    if (events_out) *events_out = ev;
    te_free(e);
    return 0;

tier_fail:
    te_free(e);
    return 1;
}

#undef TIER_CHECK

#endif /* TXN_TIER_LIB_H */
