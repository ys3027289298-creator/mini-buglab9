#include <stddef.h>
/* 副本同步：把主本的位置同步到副本。 */
typedef struct { unsigned lsn; int valid; } rep_t;
void rep_init(rep_t *r);
int  rep_sync(rep_t *r, unsigned lsn);
unsigned rep_pos(const rep_t *r);
