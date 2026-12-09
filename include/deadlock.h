#include <stddef.h>
/* 死锁检测：按等待图找环。 */
#define DL 8
typedef struct { int from; int to; } dledge_t;
typedef struct { int n; dledge_t e[32]; } dlgraph_t;
void dl_init(dlgraph_t *g);
int  dl_wait(dlgraph_t *g, int from, int to);
int  dl_cycle(const dlgraph_t *g);
