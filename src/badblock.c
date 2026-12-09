#include "badblock.h"
void bb_init(bbtab_t *t, int spare) { for (int i = 0; i < BB; i++) { t->e[i].logic = i; t->e[i].phys = i; t->e[i].bad = 0; } t->spare = spare; }
int bb_map(bbtab_t *t, int logic) {
    if (logic < 0 || logic >= BB) return -1;
    return t->e[logic].phys;
}
int bb_remap(bbtab_t *t, int logic) {
    if (logic < 0 || logic >= BB) return 0;
    /* 重映射时没有把备用块数减一，备用块能被无限次重映射出去 */
    t->e[logic].bad = 1;
    t->e[logic].phys = BB + t->spare;
    return 1;
}
