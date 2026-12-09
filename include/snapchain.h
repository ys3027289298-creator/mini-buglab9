#include <stddef.h>
/* 快照链：按序号取，链上每一环指向前一环。 */
#define SC 8
typedef struct { int seq; int val; int prev; } scnode_t;
typedef struct { scnode_t n[SC]; int head; int used; } sct_t;
void sc_init(sct_t *t);
int  sc_put(sct_t *t, int val);
int  sc_at(const sct_t *t, int seq, int *val);
