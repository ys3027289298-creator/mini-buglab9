#include <stddef.h>
/* 内存压缩：把碎片整理成连续空间。 */
#define MC 32
typedef struct { unsigned char used[MC]; int hole; } mc_t;
void mc_init(mc_t *t);
int  mc_alloc(mc_t *t, int n);
int  mc_compact(mc_t *t);
