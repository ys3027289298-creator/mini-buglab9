#include <stddef.h>
/* 副本同步：把主本的位置同步到副本。
 * 副本位置只增不减：不小于当前位置的 lsn 被接受（相等为空操作并返回 1），
 * 比当前位置小的 lsn 被拒绝、不改变副本位置并返回 0。 */
typedef struct { unsigned lsn; int valid; } rep_t;
void rep_init(rep_t *r);
int  rep_sync(rep_t *r, unsigned lsn);
unsigned rep_pos(const rep_t *r);
