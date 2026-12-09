#include <stddef.h>
/* 写放大统计：逻辑写入量与物理写入量。 */
typedef struct { unsigned long logical; unsigned long phys; } wa_t;
void wa_init(wa_t *w);
void wa_add(wa_t *w, unsigned long logic);
unsigned long wa_amp(const wa_t *w);
