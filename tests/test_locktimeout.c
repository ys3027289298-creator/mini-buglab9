#include <stdio.h>
#include "locktimeout.h"
int main(void) {
    lt_t l;
    lt_init(&l, 100);
    lt_begin(&l, 0);
    printf("locktimeout: at 50 expired=%d (expect 1)\n", lt_expired(&l, 50));
    printf("locktimeout: at 100 expired=%d (expect 0)\n", lt_expired(&l, 100));
    return 0;
}
