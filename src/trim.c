#include "trim.h"

void trim_init(trim_t *t) {
    for (int i = 0; i < TR; i++) t->used[i] = 0;
    t->freed = 0;
}

int trim_mark(trim_t *t, int from, int n) {
    if (from < 0 || n <= 0 || from + n > TR) return 0;
    for (int i = 0; i < n; i++) t->used[from + i] = 0;
    t->freed += n;
    return 1;
}

/* 空闲块总数（逐块扫描，与 used 标记口径一致）。 */
int trim_free_count(const trim_t *t) {
    int n = 0;
    for (int i = 0; i < TR; i++)
        if (!t->used[i]) n++;
    return n;
}

/* 统计极大连续空闲段（run）数：连续的空闲块只算一段，
 * 只有“占用 -> 空闲”的跳变才开启新段。
 * 修复前这里逐块计数（每个空闲块 +1），导致 8 个连在一起的
 * 空闲块被报成 8 段，上层据此误判碎片严重。 */
int trim_run(trim_t *t) {
    int segs = 0;
    int prev_free = 0;
    for (int i = 0; i < TR; i++) {
        int cur_free = !t->used[i];
        if (cur_free && !prev_free) segs++;
        prev_free = cur_free;
    }
    return segs;
}
