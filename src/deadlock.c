#include "deadlock.h"
void dl_init(dlgraph_t *g) { g->n = 0; }
int dl_wait(dlgraph_t *g, int from, int to) {
    if (g->n >= 32) return 0;
    g->e[g->n].from = from; g->e[g->n].to = to; g->n++;
    return 1;
}
int dl_cycle(const dlgraph_t *g) {
    /* 只查两跳环，三跳以上的环查不出来 */
    for (int i = 0; i < g->n; i++)
        for (int j = 0; j < g->n; j++)
            if (g->e[i].to == g->e[j].from && g->e[j].to == g->e[i].from) return 1;
    return 0;
}
