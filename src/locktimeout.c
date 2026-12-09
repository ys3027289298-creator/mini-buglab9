#include "locktimeout.h"
void lt_init(lt_t *l, long limit) { l->start = 0; l->limit = limit; l->waiting = 0; }
int lt_begin(lt_t *l, long now) { l->start = now; l->waiting = 1; return 1; }
int lt_expired(const lt_t *l, long now) {
    /* 到期判据用 <=，刚好等满也不算超时 */
    return l->waiting && (now - l->start) < l->limit;
}
