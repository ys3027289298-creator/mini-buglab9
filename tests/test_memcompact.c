/*
 * test_memcompact.c — 遗留 32 块 mc_t 模型的基线场景。
 *
 * 复现任务开头的现象并验证最小修复路径：
 *   32 块中占用 20 块，空闲 12 块分散成 6 个长度为 2 的洞；
 *   申请连续 12 块时总量足够但首次适配失败（mc_alloc 返回 -1）；
 *   mc_compact 把占用位压缩到前部后，同样的申请成功；
 *   整理前后空闲块总数不变（12）。
 */
#include <stdio.h>
#include <assert.h>
#include "memcompact.h"

int main(void) {
    mc_t t;
    mc_init(&t);

    /* 先全部占用，再挖出 6 个长度为 2 的洞：[2,3],[7,8],...,[27,28]。 */
    for (int i = 0; i < MC; i++) t.used[i] = 1;
    int holes = 0;
    for (int h = 0; h < 6; h++) {
        int p = 2 + h * 5;          /* 2,7,12,17,22,27 */
        t.used[p] = 0;
        t.used[p + 1] = 0;
        holes++;
    }

    int free_before = 0;
    for (int i = 0; i < MC; i++) free_before += !t.used[i];
    printf("memcompact-baseline: N=%d used=%d free=%d holes=%d (each hole 2 blocks)\n",
           MC, MC - free_before, free_before, holes);
    assert(free_before == 12);

    const int REQ = 12; /* 恰好等于空闲总量，但最大连续段只有 2 */
    int r = mc_alloc(&t, REQ);
    printf("memcompact-baseline: alloc(%d) before compact -> %d (expect -1)\n", REQ, r);
    assert(r == -1);

    int moved = mc_compact(&t);
    printf("memcompact-baseline: compact move events=%d\n", moved);
    assert(moved > 0);

    /* 整理结果：20 个占用位连续压在 [0,20)，12 个空闲位连续在 [20,32)。 */
    for (int i = 0; i < MC; i++) {
        if (i < MC - free_before) assert(t.used[i] == 1);
        else assert(t.used[i] == 0);
    }

    int free_after_compact = 0;
    for (int i = 0; i < MC; i++) free_after_compact += !t.used[i];
    printf("memcompact-baseline: free before=%d after compact=%d (must be equal)\n",
           free_before, free_after_compact);
    assert(free_after_compact == free_before);

    r = mc_alloc(&t, REQ);
    printf("memcompact-baseline: alloc(%d) after compact -> block %d (expect start=20)\n", REQ, r);
    assert(r == MC - REQ); /* 压缩后连续空闲段恰从第 20 块开始 */

    printf("test_memcompact: PASS (32-block baseline: fragmented fail -> compact -> success)\n");
    return 0;
}
