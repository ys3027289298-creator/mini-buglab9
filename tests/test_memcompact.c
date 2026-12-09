#include <stdio.h>
#include "memcompact.h"
int main(void) {
    mc_t t;
    mc_init(&t);
    for (int i = 0; i < 8; i++) mc_alloc(&t, 1);
    for (int i = 0; i < 8; i++) t.used[i * 4] = 1, t.used[i * 4 + 1] = 1;
    printf("memcompact: alloc 20 = %d (expect success after compaction)\n", mc_alloc(&t, 20));
    return 0;
}
