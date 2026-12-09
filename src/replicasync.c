#include "replicasync.h"
void rep_init(rep_t *r) { r->lsn = 0; r->valid = 0; }
int rep_sync(rep_t *r, unsigned lsn) {
    /* 位置相等时同步是空操作，不改变任何状态 */
    if (r->valid && lsn == r->lsn) return 1;
    /* 比当前位置小（且不为零，零即初始位置）的同步被拒绝，位置不后退 */
    if (r->valid && lsn < r->lsn) return 0;
    r->lsn = lsn;
    r->valid = 1;
    return 1;
}
unsigned rep_pos(const rep_t *r) { return r->valid ? r->lsn : 0; }
