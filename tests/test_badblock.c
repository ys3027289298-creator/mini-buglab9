#include <stdio.h>
#include <time.h>
#include "badblock.h"

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

/* 统计当前被两处以上逻辑块占用的物理块个数 */
static int phys_shared(const bbtab_t *t) {
    int shared = 0;
    for (int p = 0; p < BB + 4096; p++) {
        int n = 0;
        for (int i = 0; i < BB; i++) if (t->e[i].phys == p) n++;
        if (n > 1) shared++;
    }
    return shared;
}

/* 扫过 spare = 1..1024 每一档：成功次数等于 spare(受逻辑块数限制)，
   多出来的全部失败，物理块唯一，备用块数不为负 */
static void sweep_spare(void) {
    for (int spare = 1; spare <= 1024; spare++) {
        bbtab_t t;
        bb_init(&t, spare);
        int base = t.spare;
        int ok = 0;
        for (int l = 0; l < 64; l++) {
            int r = bb_remap(&t, l % BB);
            if (r) ok++;
            CHECK(t.spare >= 0, "每一档备用块数下备用块数都不应为负");
        }
        CHECK(ok == (spare < BB ? spare : BB), "成功次数应受 spare 与逻辑块数限制");
        CHECK(t.spare == base - ok, "每次成功重映射备用块数应减一");
        CHECK(t.spare >= 0, "备用块数不应为负");
        CHECK(phys_shared(&t) == 0, "重映射后一个物理块不能被多处逻辑块共用");
    }
}

int main(void) {
    fails = 0;

    /* 原场景：只有 1 个备用块，三次重映射只有第一次成功 */
    bbtab_t t;
    bb_init(&t, 1);
    int r1 = bb_remap(&t, 3);
    int r2 = bb_remap(&t, 5);
    int r3 = bb_remap(&t, 7);
    CHECK(r1 == 1 && r2 == 0 && r3 == 0, "备用块用完前成功、用完之后必须失败");
    CHECK(t.spare == 0, "一次成功重映射后备用块数减一");
    CHECK(phys_shared(&t) == 0, "三块逻辑块不能指向同一物理块");
    CHECK(bb_map(&t, 3) != bb_map(&t, 5) && bb_map(&t, 3) != bb_map(&t, 7)
          && bb_map(&t, 5) != bb_map(&t, 7), "逻辑块物理位置互不相同");

    /* 同一逻辑块重复重映射不应再占用备用块 */
    bbtab_t d;
    bb_init(&d, 4);
    CHECK(bb_remap(&d, 2) == 1, "首次重映射成功");
    CHECK(bb_remap(&d, 2) == 0, "同一逻辑块再次重映射必须失败");
    CHECK(d.spare == 3, "失败的重复重映射不消耗备用块");

    /* 坏块数超过备用块数：超出的全部失败 */
    bbtab_t e;
    bb_init(&e, 3);
    for (int l = 0; l < BB; l++) {
        int want = l < 3 ? 1 : 0;
        CHECK(bb_remap(&e, l) == want, "坏块数超过 spare 时多出的重映射应失败");
    }

    /* 连续重映射一万次：备用块数不为负，任意时刻无共享物理块 */
    bbtab_t f;
    bb_init(&f, BB);
    for (int i = 0; i < 10000; i++) {
        bb_remap(&f, i % BB);
        CHECK(f.spare >= 0, "连续重映射后备用块数不应为负");
        CHECK(phys_shared(&f) == 0, "连续重映射后不能有共享物理块");
    }
    CHECK(f.spare == 0, "备用块数耗尽后保持为 0");

    /* 单次重映射不超过 100 微秒：只计时成功路径，按批量均值衡量操作本身的开销，
       避免单次插桩被调度抖动误判 */
    enum { TABLES = 1024 };
    static bbtab_t g[TABLES];
    for (int i = 0; i < TABLES; i++) bb_init(&g[i], BB);
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < TABLES; i++)
        for (int l = 0; l < BB; l++) bb_remap(&g[i], l);
    clock_gettime(CLOCK_MONOTONIC, &b);
    double total_us = (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3;
    double per_us = total_us / (TABLES * BB);
    CHECK(per_us < 100.0, "单次重映射应不超过 100 微秒");

    sweep_spare();

    printf("badblock: fails=%d per_us=%.3f\n", fails, per_us);
    return fails ? 1 : 0;
}
