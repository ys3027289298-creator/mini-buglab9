#include <stddef.h>
/* 页回收：按引用计数与访问位回收。 */
#define PG 16
typedef struct { int ref; int accessed; int used; } pgent_t;
typedef struct { pgent_t e[PG]; } pg_tab_t;
void pgr_init(pg_tab_t *t);
int  pgr_alloc(pg_tab_t *t);
int  pgr_reclaim(pg_tab_t *t, int n);
int  pgr_used(const pg_tab_t *t);
