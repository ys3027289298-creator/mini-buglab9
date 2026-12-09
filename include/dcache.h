#include <stddef.h>
/* 目录项缓存：按名字查，命中计数。 */
#define DC 16
typedef struct { char name[32]; int ino; int used; unsigned tick; } dcent_t;
typedef struct { dcent_t e[DC]; int n; unsigned now; } dctab_t;
void dc_init(dctab_t *t);
int  dc_lookup(dctab_t *t, const char *name, int *ino);
void dc_add(dctab_t *t, const char *name, int ino);
