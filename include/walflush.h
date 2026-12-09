#include <stddef.h>
/* 日志刷盘：按序号刷，返回刷到哪。 */
typedef struct { unsigned flushed; unsigned written; } wf_t;
void wf_init(wf_t *w);
void wf_write(wf_t *w, unsigned lsn);
unsigned wf_flush(wf_t *w);
