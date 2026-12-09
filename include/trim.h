#include <stddef.h>
/* 空间回收：把连续的空闲块合并成一段并归还。 */
#define TR 32
typedef struct { unsigned char used[TR]; int freed; } trim_t;
void trim_init(trim_t *t);
int  trim_mark(trim_t *t, int from, int n);
int  trim_run(trim_t *t);
