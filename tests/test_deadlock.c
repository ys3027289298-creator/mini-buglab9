#include <stdio.h>
#include "deadlock.h"
int main(void) {
    dlgraph_t g;
    dl_init(&g);
    dl_wait(&g, 1, 2);
    dl_wait(&g, 2, 3);
    dl_wait(&g, 3, 1);
    printf("deadlock: 3-cycle detected=%d (expect 1)\n", dl_cycle(&g));
    return 0;
}
