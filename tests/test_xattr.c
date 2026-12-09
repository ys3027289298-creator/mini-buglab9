#include <stdio.h>
#include <string.h>
#include "xattr.h"
int main(void) {
    static xtab_t t;
    static char nm[20];
    xa_init(&t);
    xa_set(&t, "abc", 7);
    int v = 0;
    printf("xattr: abc=%d\n", xa_get(&t, "abc", &v));
    memset(nm, 'z', 16); nm[16] = 0;
    xa_set(&t, nm, 9);
    printf("xattr: 16-char name get=%d (expect 1)\n", xa_get(&t, nm, &v));
    return 0;
}
