#include <stdio.h>
#include "trim.h"
int main(void) {
    trim_t t;
    trim_init(&t);
    for (int i = 0; i < TR; i++) t.used[i] = 1;
    trim_mark(&t, 4, 8);
    printf("trim: freed=%d segments=%d (expect 1 segment)\n", t.freed, trim_run(&t));
    return 0;
}
