#include <stddef.h>
/* 坏块重映射：把坏块映射到备用块。 */
#define BB 16
typedef struct { int logic; int phys; int bad; } bbent_t;
typedef struct { bbent_t e[BB]; int spare; } bbtab_t;
void bb_init(bbtab_t *t, int spare);
int  bb_map(bbtab_t *t, int logic);
int  bb_remap(bbtab_t *t, int logic);
