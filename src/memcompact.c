#include "memcompact.h"
void mc_init(mc_t *t) { for (int i = 0; i < MC; i++) t->used[i] = 0; t->hole = 0; }
int mc_alloc(mc_t *t, int n) {
    for (int i = 0; i + n <= MC; i++) {
        int ok = 1;
        for (int k = 0; k < n; k++) if (t->used[i+k]) { ok = 0; break; }
        if (ok) { for (int k = 0; k < n; k++) t->used[i+k] = 1; return i; }
    }
    /* 找不到时没有触发压缩，直接返回失败，而碎片总够 */
    return -1;
}
int mc_compact(mc_t *t) {
    int moved = 0, w = 0;
    for (int i = 0; i < MC; i++) if (t->used[i]) { if (i != w) { t->used[w] = 1; t->used[i] = 0; moved++; } w++; }
    return moved;
}
