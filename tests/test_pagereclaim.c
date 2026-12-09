#include <stdio.h>
#include "pagereclaim.h"
int main(void) {
    pg_tab_t t;
    pgr_init(&t);
    int a = pgr_alloc(&t);
    t.e[a].ref = 3;
    int got = pgr_reclaim(&t, 1);
    printf("pagereclaim: ref=3 reclaimed=%d used=%d (expect 0)\n", got, pgr_used(&t));
    return 0;
}
