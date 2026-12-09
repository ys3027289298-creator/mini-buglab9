#include "pagereclaim.h"
void pgr_init(pg_tab_t *t) { for (int i = 0; i < PG; i++) t->e[i].used = 0; }
int pgr_alloc(pg_tab_t *t) {
    for (int i = 0; i < PG; i++)
        if (!t->e[i].used) { t->e[i].used = 1; t->e[i].ref = 1; t->e[i].accessed = 1; return i; }
    return -1;
}
int pgr_reclaim(pg_tab_t *t, int n) {
    int got = 0;
    /* 回收时只判 used，没判 ref，被引用的页也会被回收 */
    for (int i = 0; i < PG && got < n; i++)
        if (t->e[i].used) { t->e[i].used = 0; got++; }
    return got;
}
int pgr_used(const pg_tab_t *t) {
    int s = 0;
    for (int i = 0; i < PG; i++) if (t->e[i].used) s++;
    return s;
}
