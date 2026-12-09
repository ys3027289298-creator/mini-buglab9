#include <stdio.h>
#include <assert.h>
#include "dcache.h"

/* 原始冒烟用例：容量 16，加入 20 条后最老的 f0..f3 应被 LRU 淘汰。 */
int main(void) {
    static dctab_t t;
    dc_init(&t);
    assert(dc_capacity(&t) == DC);
    char nm[16];
    for (int i = 0; i < 20; i++) { snprintf(nm, sizeof nm, "f%d", i); dc_add(&t, nm, i); }
    assert(dc_size(&t) == DC);
    int ino = -1;
    int got0 = dc_lookup(&t, "f0", &ino);
    printf("dcache: lookup f0=%d (expect 0, evicted)\n", got0);
    assert(got0 == 0);
    int got19 = dc_lookup(&t, "f19", &ino);
    printf("dcache: lookup f19=%d ino=%d (expect 1,19)\n", got19, ino);
    assert(got19 == 1 && ino == 19);
    /* 新加进去的立即查得到 */
    assert(dc_add(&t, "new-key", 777) == 1);
    assert(dc_lookup(&t, "new-key", &ino) == 1 && ino == 777);
    dc_destroy(&t);
    printf("test_dcache OK\n");
    return 0;
}
