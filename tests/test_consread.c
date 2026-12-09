#include <stdio.h>
#include "consread.h"
int main(void) {
    crtab_t t;
    cr_init(&t);
    cr_put(&t, 1, 100, 1);
    cr_put(&t, 1, 200, 2);
    int v = 0;
    cr_get(&t, 1, 1, &v);
    printf("consread: at ver1 val=%d (expect 100)\n", v);
    return 0;
}
