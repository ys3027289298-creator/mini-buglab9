#ifndef TXNENGINE_H
#define TXNENGINE_H

/*
 * txnengine —— 事务写集冲突判定引擎（可伸缩版）。
 *
 * 与种子里的 txtab_t（r[32]、O(n^2) 全表两两比较）并存：
 *   - src/txnconflict.c 保持题面 API（txn_init/txn_write/txn_commit/
 *     txn_conflict）不变，修复“自己跟自己冲突”的根因；
 *   - 本引擎用两张开放寻址哈希表把“一次冲突判定”做成期望 O(1)，
 *     支撑 1 万事务 / 2 万键档位与 ≤100ns 的单次判定门限，
 *     并被 C 验收、档位扫描、延迟基准与 Python 服务端（ctypes）共用，
 *     全链路只有这一套冲突口径。
 *
 * 冲突语义（与任务四条判据一一对应）：
 *   R1 同一事务对同一键的多次写 -> 同一 (txn,key) 边，判 SELF，不算冲突；
 *   R2 两个不同事务写同一个键   -> 写集相交，判 CONFLICT；
 *   R3 两个事务写不同的键       -> 写集不相交，无冲突；
 *   R4 已提交事务的写集永久保留 -> 新事务写同一键仍判 CONFLICT。
 * 冲突关系是对称的（te_pair_conflict）；写入路径上“后来者”被记为
 * conflict 事件的 newcomer（先写者为 peer，通常即先提交者）。
 */

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 单次判定结论 */
enum {
    TE_VERDICT_CLEAN    = 0, /* 该键此前没有任何事务写过 */
    TE_VERDICT_SELF     = 1, /* 同一事务对同一键的重复写（R1） */
    TE_VERDICT_CONFLICT = 2  /* 该键已有另一个事务写过（R2/R4） */
};

/* 事务生命周期状态 */
enum {
    TE_TXN_ACTIVE    = 0,
    TE_TXN_COMMITTED = 1,
    TE_TXN_ABORTED   = 2,
    TE_TXN_CONFLICT  = 3  /* 本事务某次写在写入路径被判冲突，提交被拒绝 */
};

/* 一次冲突事件：一个“新事务首次触碰已有主键”的写入 */
typedef struct {
    uint32_t newcomer; /* 触发冲突的新事务 id */
    uint32_t peer;     /* 键的首个写者 id（代表对手，常为已提交事务） */
    uint32_t key;      /* 键 id（服务端由字符串键登记映射） */
    uint32_t phase;    /* 0=write-path，1=commit-path */
    uint64_t seq;      /* 事件序号（从 1 开始） */
} te_conflict_t;

/* 一条写入记录（含同事务重复写，用于对账） */
typedef struct {
    uint32_t txn;
    uint32_t key;
    uint32_t seq; /* 该事务内的写序号，从 1 开始 */
} te_write_rec_t;

typedef struct txnengine txnengine_t;

/* 生命周期；te_new 失败返回 NULL（内存不足）。 */
txnengine_t *te_new(void);
void         te_free(txnengine_t *e);
void         te_reset(txnengine_t *e);

/* 登记事务（幂等）。txn/key 均从 1 开始，0 为非法值。返回 0 成功，<0 参数错误。 */
int te_begin(txnengine_t *e, uint32_t txn);

/*
 * 服务端写入路径入口：记录一次 (txn,key) 写并当场判定。
 *   verdict_out 输出 TE_VERDICT_*（可为 NULL）；
 *   peer_out    在 CONFLICT 时输出对手事务 id（可为 NULL）。
 * 返回：0 = 已记录且无冲突（CLEAN/SELF）；1 = 判定冲突（写入与事件仍记录）；
 *      <0 = 参数/内存错误。
 */
int te_write(txnengine_t *e, uint32_t txn, uint32_t key,
             uint32_t *peer_out, int *verdict_out);

/* 纯判定、不修改引擎；延迟基准与只读查询使用。返回 TE_VERDICT_*，<0 错误。 */
int te_judge(const txnengine_t *e, uint32_t txn, uint32_t key,
             uint32_t *peer_out);

/* 提交/中止。曾在写入路径被判冲突（doomed）的事务 te_commit 返回 1 且
 * 状态置 TE_TXN_CONFLICT；正常提交返回 0 并置 TE_TXN_COMMITTED。 */
int te_commit(txnengine_t *e, uint32_t txn);
int te_abort(txnengine_t *e, uint32_t txn);

/* 两个事务的不同键写集是否相交（对称关系，与状态/先后无关；a==b 返回 0）。 */
int te_pair_conflict(const txnengine_t *e, uint32_t a, uint32_t b);

/* 该事务是否与任意其他事务存在写集相交（关系口径，冲突两端都置位）。 */
int te_txn_relation_conflict(const txnengine_t *e, uint32_t txn);

/* 状态与规模访问器；未知 txn/key 返回安全零值。 */
int      te_txn_status(const txnengine_t *e, uint32_t txn);
uint32_t te_txn_key_count(const txnengine_t *e, uint32_t txn);
uint32_t te_txn_write_count(const txnengine_t *e, uint32_t txn);
uint32_t te_key_writer_count(const txnengine_t *e, uint32_t key);
uint32_t te_key_count(const txnengine_t *e);

/* 计数 */
uint64_t te_write_count(const txnengine_t *e);      /* 全部写调用（含重复） */
uint64_t te_conflict_count(const txnengine_t *e);  /* 冲突事件数 */
uint64_t te_self_write_count(const txnengine_t *e);/* 同事务同键重复写次数 */
uint64_t te_judge_count(const txnengine_t *e);     /* te_judge 调用次数 */

/* 冲突日志 / 写记录遍历（i 从 0 开始；越界返回 NULL）。
 * 另有 *_get 以标量出参方式供 ctypes 绑定，避免跨语言结构体布局。 */
uint64_t               te_conflict_total(const txnengine_t *e);
const te_conflict_t   *te_conflict_at(const txnengine_t *e, uint64_t i);
int te_conflict_get(const txnengine_t *e, uint64_t i,
                    uint32_t *newcomer, uint32_t *peer, uint32_t *key,
                    uint32_t *phase, uint64_t *seq);

uint64_t               te_write_total(const txnengine_t *e);
const te_write_rec_t  *te_write_at(const txnengine_t *e, uint64_t i);
int te_write_get(const txnengine_t *e, uint64_t i,
                 uint32_t *txn, uint32_t *key, uint32_t *seq);

#ifdef __cplusplus
}
#endif

#endif /* TXNENGINE_H */
