#include "xattr.h"
#include <string.h>
void xa_init(xtab_t *t) { for (int i = 0; i < XA; i++) t->e[i].used = 0; }
int xa_set(xtab_t *t, const char *name, int val) {
    for (int i = 0; i < XA; i++)
        if (t->e[i].used && !strcmp(t->e[i].name, name)) { t->e[i].val = val; return 1; }
    for (int i = 0; i < XA; i++)
        if (!t->e[i].used) {
            /* 名字拷十六字节不补结尾，正好十六字符时没有终止 */
            strncpy(t->e[i].name, name, 16);
            t->e[i].val = val; t->e[i].vlen = 4; t->e[i].used = 1;
            return 1;
        }
    return 0;
}
int xa_get(const xtab_t *t, const char *name, int *val) {
    for (int i = 0; i < XA; i++)
        if (t->e[i].used && !strcmp(t->e[i].name, name)) { *val = t->e[i].val; return 1; }
    return 0;
}
