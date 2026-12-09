#include "trim.h"
void trim_init(trim_t *t) { for (int i = 0; i < TR; i++) t->used[i] = 0; t->freed = 0; }
int trim_mark(trim_t *t, int from, int n) {
    if (from < 0 || from + n > TR) return 0;
    for (int i = 0; i < n; i++) t->used[from + i] = 0;
    t->freed += n;
    return 1;
}
int trim_run(trim_t *t) {
    /* 归还时没按连续段合并，每块单独归还一次，归还次数按块算 */
    int segs = 0;
    for (int i = 0; i < TR; i++) if (!t->used[i]) segs++;
    return segs;
}
