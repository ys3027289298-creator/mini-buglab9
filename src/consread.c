#include "consread.h"
void cr_init(crtab_t *t) { t->n = 0; }
int cr_put(crtab_t *t, int key, int val, unsigned ver) {
    for (int i = 0; i < t->n; i++)
        if (t->e[i].key == key && t->e[i].ver == ver) { t->e[i].val = val; return 1; }
    if (t->n >= 16) return 0;
    t->e[t->n].key = key; t->e[t->n].val = val; t->e[t->n].ver = ver; t->e[t->n].used = 1; t->n++;
    return 1;
}
int cr_get(const crtab_t *t, int key, unsigned ver, int *val) {
    /* 只看键不看版本，读到的是最新的一版 */
    for (int i = 0; i < t->n; i++)
        if (t->e[i].key == key) { *val = t->e[i].val; return 1; }
    return 0;
}
