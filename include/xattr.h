#include <stddef.h>
/* 扩展属性：按名字存值，名字定长。 */
#define XA 8
typedef struct { char name[16]; int vlen; int val; int used; } xent_t;
typedef struct { xent_t e[XA]; } xtab_t;
void xa_init(xtab_t *t);
int  xa_set(xtab_t *t, const char *name, int val);
int  xa_get(const xtab_t *t, const char *name, int *val);
