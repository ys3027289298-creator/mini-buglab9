#include <stddef.h>
/* 死锁检测：按等待图找环。
 * 最多 DL 个线程、DL_MAXE 条等待边；
 * dl_cycle 用三色迭代 DFS，自环、两跳环、任意长度的多跳环都能检出。 */
#define DL 1024
#define DL_MAXE 8192
typedef struct { int from; int to; } dledge_t;
typedef struct { int n; dledge_t e[DL_MAXE]; } dlgraph_t;
void dl_init(dlgraph_t *g);
int  dl_wait(dlgraph_t *g, int from, int to);
int  dl_cycle(const dlgraph_t *g);
