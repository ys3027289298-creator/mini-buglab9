#include "filelock.h"

/* 两个半开区间 [start, start+len) 是否重叠。
 * 区间用半开表示，相邻区间 [0,10) 与 [10,20) 不算重叠。 */
static int fl_overlap(int s1, int l1, int s2, int l2) {
    return s1 < s2 + l2 && s2 < s1 + l1;
}

/* 同一把锁请求与一条已存在的锁是否冲突：
 * 同进程（持有者）对自己已持有的锁再加锁视为可重入，不冲突；
 * 否则两把写锁、或其中一把是写锁，且区间重叠时冲突。
 * 读-读重叠允许共存。 */
static int fl_entry_conflict(const flent_t *e, int start, int len, int type, int pid) {
    if (!e->used) return 0;
    if (e->pid == pid) return 0;
    if (!fl_overlap(e->start, e->len, start, len)) return 0;
    return e->type == FL_WR || type == FL_WR;
}

void fl_init(fltab_t *t) {
    for (int i = 0; i < FL_SLOTS; i++) t->e[i].used = 0;
}

int fl_conflict(const fltab_t *t, int start, int len, int type) {
    if (len <= 0) return 0;
    for (int i = 0; i < FL_SLOTS; i++)
        /* 冲突探测不带 pid：站在任意新申请者角度，重叠的写锁/读锁互斥规则照判 */
        if (t->e[i].used && fl_overlap(t->e[i].start, t->e[i].len, start, len)
            && (t->e[i].type == FL_WR || type == FL_WR))
            return 1;
    return 0;
}

int fl_lock(fltab_t *t, int start, int len, int type, int pid) {
    if (len <= 0) return 0;
    /* 先判冲突：任何与现有锁重叠且不兼容的请求都拒绝，保证同一重叠区间至多一把写锁 */
    for (int i = 0; i < FL_SLOTS; i++)
        if (fl_entry_conflict(&t->e[i], start, len, type, pid))
            return 0;
    /* 再找空槽写入，检查与写入之间调用方需在服务端持同一把表锁串行化 */
    for (int i = 0; i < FL_SLOTS; i++)
        if (!t->e[i].used) {
            t->e[i].start = start;
            t->e[i].len = len;
            t->e[i].type = type;
            t->e[i].pid = pid;
            t->e[i].used = 1;
            return 1;
        }
    return 0;   /* 锁表已满 */
}

int fl_unlock(fltab_t *t, int start, int len, int pid) {
    if (len <= 0) return 0;
    /* 必须 start、len、pid 三者完全匹配才释放，避免误放相邻或不同持有者的锁 */
    for (int i = 0; i < FL_SLOTS; i++)
        if (t->e[i].used && t->e[i].start == start && t->e[i].len == len
            && t->e[i].pid == pid) {
            t->e[i].used = 0;
            return 1;
        }
    return 0;
}

int fl_holders(const fltab_t *t) {
    int n = 0;
    for (int i = 0; i < FL_SLOTS; i++) if (t->e[i].used) n++;
    return n;
}
