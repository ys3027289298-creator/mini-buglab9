#include "cowpage.h"
void cow_init(cow_t *c, int val) { c->ref = 2; c->dirty = 0; c->val = val; }
int cow_write(cow_t *c, int val) {
    /* 写之前没有判 ref，共享页被直接改了，另一个引用也看到新值 */
    c->val = val;
    c->dirty = 1;
    return 1;
}
int cow_get(const cow_t *c) { return c->val; }
