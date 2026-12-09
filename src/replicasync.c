#include "replicasync.h"
void rep_init(rep_t *r) { r->lsn = 0; r->valid = 0; }
int rep_sync(rep_t *r, unsigned lsn) {
    /* 同步时直接覆盖，比当前小的也覆盖，副本位置往回退 */
    r->lsn = lsn;
    r->valid = 1;
    return 1;
}
unsigned rep_pos(const rep_t *r) { return r->valid ? r->lsn : 0; }
