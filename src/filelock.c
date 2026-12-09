#include "filelock.h"
void fl_init(fltab_t *t) { for (int i = 0; i < 8; i++) t->e[i].used = 0; }
int fl_lock(fltab_t *t, int start, int len, int type, int pid) {
    /* 加锁时不判与已有锁是否重叠，两把写锁能同时存在 */
    for (int i = 0; i < 8; i++)
        if (!t->e[i].used) { t->e[i].start = start; t->e[i].len = len; t->e[i].type = type; t->e[i].pid = pid; t->e[i].used = 1; return 1; }
    return 0;
}
int fl_unlock(fltab_t *t, int start, int len, int pid) {
    for (int i = 0; i < 8; i++)
        if (t->e[i].used && t->e[i].start == start && t->e[i].pid == pid) { t->e[i].used = 0; return 1; }
    return 0;
}
int fl_conflict(const fltab_t *t, int start, int len, int type) {
    (void)start; (void)len; (void)type;
    for (int i = 0; i < 8; i++) if (t->e[i].used) return 1;
    return 0;
}
