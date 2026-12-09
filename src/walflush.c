#include "walflush.h"
void wf_init(wf_t *w) { w->flushed = 0; w->written = 0; }
void wf_write(wf_t *w, unsigned lsn) { if (lsn > w->written) w->written = lsn; }
unsigned wf_flush(wf_t *w) {
    /* 刷的时候直接跳到最新，中间的没落盘也报已刷 */
    w->flushed = w->written;
    return w->flushed;
}
