#include "pagereclaim.h"

void pgr_init(pg_tab_t *t) {
    for (int i = 0; i < PG; i++) {
        t->e[i].used = 0;
        t->e[i].ref = 0;
        t->e[i].accessed = 0;
    }
    t->hint = 0;
}

int pgr_alloc(pg_tab_t *t) {
    /* 从游标起环形扫描至多 PG 项：顺序批量分配时每次只看一个槽（O(PG) 填满），
     * 回收释放的低下标槽在游标绕回后仍会被复用；任意状态下只要有空闲槽就必能找到。 */
    for (int step = 0; step < PG; step++) {
        int i = t->hint;
        t->hint = (t->hint + 1 == PG) ? 0 : t->hint + 1;
        if (!t->e[i].used) {
            t->e[i].used = 1;
            t->e[i].ref = 1;        /* 分配者自身持有一个引用 */
            t->e[i].accessed = 1;   /* 初始访问位 */
            return i;
        }
    }
    return -1;
}

int pgr_ref(pg_tab_t *t, int i) {
    if (i < 0 || i >= PG || !t->e[i].used) return -1;
    return ++t->e[i].ref;
}

int pgr_unref(pg_tab_t *t, int i) {
    if (i < 0 || i >= PG || !t->e[i].used) return -1;
    if (t->e[i].ref > 0) t->e[i].ref--;
    return t->e[i].ref;
}

int pgr_reclaim(pg_tab_t *t, int n) {
    if (n <= 0) return 0;
    int got = 0;
    /* 回收判据：页在用(used) 且引用数为 0(ref==0)。
     * 旧实现只判 used，ref=1/ref=3 的页也被收走；页块随后被重新分配，
     * 仍持有引用的进程读到的就是别人的内容（且不会有越界报错）。
     * ref>0 的页一律跳过；ref==0 的页在请求配额内按下标顺序回收，
     * 一次回收数绝不超过 n。 */
    for (int i = 0; i < PG && got < n; i++) {
        pgent_t *p = &t->e[i];
        if (p->used && p->ref == 0) {
            /* 回收即摘链：清 used/ref/accessed，槽位回到空闲池，
             * 回收路径此后不再访问该块；直到 pgr_alloc 把它重新
             * 分配给新的所有者并重置为新状态。 */
            p->used = 0;
            p->ref = 0;
            p->accessed = 0;
            got++;
        }
    }
    return got;
}

int pgr_used(const pg_tab_t *t) {
    int s = 0;
    for (int i = 0; i < PG; i++) s += t->e[i].used;
    return s;
}
