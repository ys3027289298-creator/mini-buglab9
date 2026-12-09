#include <stdio.h>
#include "badblock.h"
int main(void) {
    bbtab_t t;
    bb_init(&t, 1);
    printf("badblock: remap1=%d phys=%d\n", bb_remap(&t, 3), bb_map(&t, 3));
    printf("badblock: remap2=%d phys=%d (spare only 1)\n", bb_remap(&t, 5), bb_map(&t, 5));
    return 0;
}
