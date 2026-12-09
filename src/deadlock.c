#include <string.h>
#include "deadlock.h"

void dl_init(dlgraph_t *g) { g->n = 0; }

int dl_wait(dlgraph_t *g, int from, int to) {
    if (from < 0 || from >= DL || to < 0 || to >= DL) return 0;
    if (g->n >= DL_MAXE) return 0;
    g->e[g->n].from = from; g->e[g->n].to = to; g->n++;
    return 1;
}

/* 三色迭代 DFS 找环：白=未访问，灰=在当前搜索栈上，黑=已完结。
 * 遇到灰色后继即有环（自环的后继就是它自己，同样命中）。
 * 复杂度 O(DL + 边数)，不用递归，1024 线程也不会爆栈。 */
int dl_cycle(const dlgraph_t *g) {
    int head[DL];        /* 每个节点的邻接边链表头（边下标），-1 为空 */
    int nxt[DL_MAXE];    /* 同一链表中下一条边 */
    unsigned char color[DL];
    int estack[DL];      /* 当前 DFS 栈上的节点 */
    int istack[DL];      /* 每个栈帧遍历到哪条边 */
    memset(head, 0xff, sizeof head);   /* -1 = 空链表 */
    memset(color, 0, sizeof color);
    for (int i = 0; i < g->n; i++) {
        int f = g->e[i].from, t = g->e[i].to;
        if (f < 0 || f >= DL || t < 0 || t >= DL) continue;
        nxt[i] = head[f]; head[f] = i;
    }
    for (int s = 0; s < DL; s++) {
        if (color[s]) continue;
        int sp = 0;
        estack[0] = s; istack[0] = head[s]; color[s] = 1;
        while (sp >= 0) {
            int u = estack[sp];
            int i = istack[sp];
            if (i == -1) { color[u] = 2; sp--; continue; }
            istack[sp] = nxt[i];
            int v = g->e[i].to;
            if (color[v] == 0) {
                color[v] = 1;
                sp++;
                estack[sp] = v; istack[sp] = head[v];
            } else if (color[v] == 1) {
                return 1;
            }
        }
    }
    return 0;
}
