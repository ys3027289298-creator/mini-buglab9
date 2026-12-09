#include "snapchain.h"
void sc_init(sct_t *t) { t->head = -1; t->used = 0; }
int sc_put(sct_t *t, int val) {
    if (t->used >= SC) return 0;
    int id = t->used++;
    t->n[id].seq = t->used;
    t->n[id].val = val;
    /* 新节点指向前一个，但前一个的序号在溢出之后会重复 */
    t->n[id].prev = t->head;
    t->head = id;
    return 1;
}
int sc_at(const sct_t *t, int seq, int *val) {
    for (int i = t->head; i >= 0; i = t->n[i].prev)
        if (t->n[i].seq <= seq) { *val = t->n[i].val; return 1; }
    return 0;
}
