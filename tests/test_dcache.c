#include <stdio.h>
#include "dcache.h"
int main(void) {
    static dctab_t t;
    dc_init(&t);
    char nm[16];
    for (int i = 0; i < 20; i++) { snprintf(nm, sizeof nm, "f%d", i); dc_add(&t, nm, i); }
    int ino = 0;
    printf("dcache: lookup f0=%d (expect 0, evicted)\n", dc_lookup(&t, "f0", &ino));
    printf("dcache: lookup f19=%d\n", dc_lookup(&t, "f19", &ino));
    return 0;
}
