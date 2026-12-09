/*
 * consread 出厂回归测试：复现任务书中的线上缺陷并锁定正确语义。
 *
 * 旧 cr_get 只看键不看版本：写过两个版本后按第 1 版读，返回的是第 2 版
 * 的值，而且调用永远“成功”。这里把任务书开头的现象逐条变成断言。
 * 完整八条验收见 tests/test_consread_accept.c，50ns 性能门见
 * tests/test_consread_perf.c，持久化分层见 tests/test_consread_layers.c。
 */
#include <stdio.h>

#include "consread.h"
#include "cr_test_util.h"

int main(void) {
    crtab_t t;
    cr_init(&t);

    /* 只有一个版本时读得对。 */
    int v = -1;
    CR_CHECK(cr_put(&t, 1, 100, 1) == 1, "put key1 ver1 val100");
    CR_CHECK(cr_get(&t, 1, 1, &v) == 1 && v == 100, "single version reads its value");
    printf("consread: at ver1 val=%d (expect 100)\n", v);

    /* 写入第二个版本后，按第 1 版读必须仍是第 1 版当时写的 100，
     * 而不是第 2 版的 200——这正是线上“读旧版本全读成新的”的故障点。 */
    CR_CHECK(cr_put(&t, 1, 200, 2) == 1, "put key1 ver2 val200");
    v = 0x55555555;
    CR_CHECK(cr_get(&t, 1, 1, &v) == 1 && v == 100,
             "after two versions, read ver1 still returns 100 (not 200)");
    printf("consread: at ver1 after ver2 written val=%d (expect 100)\n", v);
    CR_CHECK(cr_get(&t, 1, 2, &v) == 1 && v == 200, "ver2 returns 200");
    printf("consread: at ver2 val=%d (expect 200)\n", v);

    /* 第三个版本：三个版本各读到各自的值。 */
    CR_CHECK(cr_put(&t, 1, 300, 3) == 1, "put key1 ver3 val300");
    int expect[3] = {100, 200, 300};
    for (unsigned ver = 1; ver <= 3; ver++) {
        v = -1;
        CR_CHECK(cr_get(&t, 1, ver, &v) == 1 && v == expect[ver - 1],
                 "three writes: each version reads its own value");
        printf("consread: key1 ver%u val=%d (expect %d)\n", ver, v, expect[ver - 1]);
    }

    /* 版本不存在 / 键不存在：读不到，且不得改写输出值。 */
    v = 123456;
    CR_CHECK(cr_get(&t, 1, 999, &v) == 0 && v == 123456,
             "missing version returns 0 and leaves *val untouched");
    CR_CHECK(cr_get(&t, 404, 1, &v) == 0 && v == 123456,
             "missing key returns 0 and leaves *val untouched");

    /* 乱序写入一个小序列，结果与顺序写一致。 */
    crtab_t s;
    cr_init(&s);
    unsigned order[5] = {3, 1, 4, 2, 5};
    int vals[6] = {0, 10, 20, 30, 40, 50};
    for (unsigned i = 0; i < 5; i++)
        CR_CHECK(cr_put(&s, 9, vals[order[i]], order[i]) == 1, "out-of-order put");
    for (unsigned ver = 1; ver <= 5; ver++) {
        int got = 0;
        CR_CHECK(cr_get(&s, 9, ver, &got) == 1 && got == vals[ver],
                 "out-of-order versions each read own value");
    }
    CR_CHECK(cr_get(&s, 9, 6, &v) == 0, "next version missing after shuffled write");

    /* 同一 (key,ver) 再次写入按更新处理（与出厂 cr_put 语义一致），
     * 且不产生重复版本行。 */
    crtab_t u;
    cr_init(&u);
    CR_CHECK(cr_put(&u, 5, 111, 1) == 1, "upsert first write");
    CR_CHECK(cr_put(&u, 5, 222, 1) == 1, "upsert same (key,ver) replaces value");
    v = 0;
    CR_CHECK(cr_get(&u, 5, 1, &v) == 1 && v == 222, "upsert reads newest value");
    cr_stats_t us;
    cr_stats(&u, &us);
    CR_CHECK(us.versions == 1, "upsert keeps a single version row");
    cr_destroy(&u);

    cr_destroy(&t);
    cr_destroy(&s);
    return cr_report_summary("test_consread");
}
