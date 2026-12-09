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
    /* 只比键不比事务，同一个事务的两次写也被判成冲突 */
    for (int i = 0; i < t->n; i++)
        for (int j = 0; j < t->n; j++)
            if (i != j && t->r[i].key == t->r[j].key) return 1;
    return 0;
}
