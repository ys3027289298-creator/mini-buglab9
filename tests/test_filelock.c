#include <stdio.h>
#include "filelock.h"
int main(void) {
    static fltab_t t;
    fl_init(&t);
    printf("filelock: lock1=%d\n", fl_lock(&t, 0, 100, 1, 10));
    printf("filelock: lock2 overlapping write=%d (expect 0)\n", fl_lock(&t, 50, 100, 1, 20));
    printf("filelock: conflict=%d\n", fl_conflict(&t, 60, 10, 1));
    return 0;
}
