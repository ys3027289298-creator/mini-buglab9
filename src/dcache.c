#include "dcache.h"
#include <string.h>
void dc_init(dctab_t *t) { for (int i = 0; i < DC; i++) t->e[i].used = 0; t->n = 0; t->now = 0; }
int dc_lookup(dctab_t *t, const char *name, int *ino) {
    for (int i = 0; i < DC; i++)
        if (t->e[i].used && !strcmp(t->e[i].name, name)) { t->e[i].tick = ++t->now; *ino = t->e[i].ino; return 1; }
    return 0;
}
void dc_add(dctab_t *t, const char *name, int ino) {
    for (int i = 0; i < DC; i++)
        if (!t->e[i].used) {
            /* 满了之后直接把最后一项覆盖，没有按 tick 淘汰 */
            strncpy(t->e[i].name, name, 31);
            t->e[i].ino = ino; t->e[i].used = 1; t->e[i].tick = ++t->now; t->n++;
            return;
        }
    strncpy(t->e[DC-1].name, name, 31);
    t->e[DC-1].ino = ino; t->e[DC-1].tick = ++t->now;
}
