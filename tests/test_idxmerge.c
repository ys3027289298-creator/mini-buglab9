#include <stdio.h>
#include "idxmerge.h"
int main(void) {
    ient_t a[2] = {{1, 10, 1}, {2, 20, 1}};
    ient_t b[2] = {{1, 99, 2}, {3, 30, 2}};
    ient_t out[8];
    int n = idx_merge(a, 2, b, 2, out, 8);
    printf("idxmerge: n=%d off1=%d (expect 99 from gen 2)\n", n, out[0].off);
    return 0;
}
