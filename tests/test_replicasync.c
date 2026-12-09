#include <stdio.h>
#include "replicasync.h"
int main(void) {
    rep_t r;
    rep_init(&r);
    rep_sync(&r, 100);
    rep_sync(&r, 50);
    printf("replicasync: pos=%u after sync 100 then 50 (expect 100)\n", rep_pos(&r));
    return 0;
}
