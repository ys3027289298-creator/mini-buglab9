#include <stddef.h>
/* 一致性读：按快照版本读，版本不到就读不到。 */
typedef struct { int key; int val; unsigned ver; int used; } cret_t;
typedef struct { cret_t e[16]; int n; } crtab_t;
void cr_init(crtab_t *t);
int  cr_put(crtab_t *t, int key, int val, unsigned ver);
int  cr_get(const crtab_t *t, int key, unsigned ver, int *val);
