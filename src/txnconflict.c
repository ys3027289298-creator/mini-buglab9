#include "txnconflict.h"
void txn_init(txtab_t *t) { t->n = 0; }
int txn_write(txtab_t *t, int txn, int key) {
    if (t->n >= 32) return 0;
    t->r[t->n].txn = txn; t->r[t->n].key = key; t->r[t->n].commit = 0; t->n++;
    return 1;
}
int txn_commit(txtab_t *t, int txn) {
    for (int i = 0; i < t->n; i++) if (t->r[i].txn == txn) t->r[i].commit = 1;
    return 1;
}
int txn_conflict(const txtab_t *t, int txn) {
    /* 冲突只可能发生在两个不同事务之间：
     * 遍历当前事务的每条写记录，只与“别的事务”在同一个键上的记录比对。
     * 同一个事务对同一键的多次写属于同一写集，绝不构成冲突（修复前只比键
     * 不比事务，自己的两条记录互相命中，压测中约三成事务被误判并发冲突）。
     * 已提交事务的记录仍保留在表中（commit 只置 commit 标志、不删除记录），
     * 所以已提交事务与新事务写同一键照样能判出。 */
    for (int i = 0; i < t->n; i++) {
        if (t->r[i].txn != txn) continue;
        for (int j = 0; j < t->n; j++) {
            if (t->r[j].txn == txn) continue;
            if (t->r[i].key == t->r[j].key) return 1;
        }
    }
    return 0;
}
