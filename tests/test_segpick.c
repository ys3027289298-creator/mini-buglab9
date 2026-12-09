#include <stdio.h>
#include "segpick.h"
int main(void) {
    seg_t s[3] = {{100, 1}, {100, 9}, {100, 5}};
    printf("segpick: picked=%d (expect 0, coldest)\n", seg_pick(s, 3));
    return 0;
}
