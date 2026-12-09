#include "badblock.h"
void bb_init(bbtab_t *t, int spare) {
    for (int i = 0; i < BB; i++) { t->e[i].logic = i; t->e[i].phys = i; t->e[i].bad = 0; }
    t->spare = spare < 0 ? 0 : spare;
}
int bb_map(bbtab_t *t, int logic) {
    if (logic < 0 || logic >= BB) return -1;
    return t->e[logic].phys;
}
int bb_remap(bbtab_t *t, int logic) {
    if (logic < 0 || logic >= BB) return 0;
    bbent_t *e = &t->e[logic];
    /* 已经重映射过的逻辑块不再占新的备用块，否则会同时占用两处物理块 */
    if (e->bad) return 0;
    /* 备用块耗尽后重映射必须失败，且不会把备用块数减成负数 */
    if (t->spare <= 0) return 0;
    /* 备用池为 [BB, BB+初始spare)，从高往低分配：
       每次成功分配都取走当前最高的空闲块并让 spare 减一，
       因此任意两次成功重映射得到的物理块必然不同。 */
    e->phys = BB + t->spare - 1;
    e->bad = 1;
    t->spare--;
    return 1;
}
