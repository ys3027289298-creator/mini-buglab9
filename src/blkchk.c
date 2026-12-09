#include "blkchk.h"

/*
 * 块校验：校验值只对数据区 [0, len-4) 计算，以小端序落在块尾 4 字节。
 * 校验值本身不参与自己的计算。
 *
 * 哈希递推 s = s*131 + b。连续 8 个字节可合并为一次 64 位运算：
 *   s' = s*131^8 + b0*131^7 + b1*131^6 + ... + b7
 * 模 2^32 意义下与逐字节的 uint32 递推结果逐位相同；
 * 不足 8 字节的尾部仍逐字节处理。
 */
#define BLK_SUM_MAGIC 131u
#define BLK_CRC_LEN   4
#define BLK_WORD      8

/* pow131[k] = 131^k mod 2^64，首次调用时构建 */
static uint64_t pow131[BLK_WORD + 1];
static int pow131_ready = 0;

static void pow131_init(void) {
    pow131[0] = 1;
    for (int k = 1; k <= BLK_WORD; k++)
        pow131[k] = pow131[k - 1] * (uint64_t)BLK_SUM_MAGIC;
    pow131_ready = 1;
}

uint32_t blk_sum(const unsigned char *blk, int len) {
    if (!pow131_ready)
        pow131_init();

    uint64_t s = 0;
    int i = 0;

    for (; i + BLK_WORD <= len; i += BLK_WORD) {
        uint64_t v = 0;
        for (int j = 0; j < BLK_WORD; j++)
            v += (uint64_t)blk[i + j] * pow131[BLK_WORD - 1 - j];
        s = s * pow131[BLK_WORD] + v;
    }
    for (; i < len; i++)
        s = s * BLK_SUM_MAGIC + blk[i];

    return (uint32_t)s; /* 低 32 位与原 uint32 递推结果一致 */
}

int blk_verify(const unsigned char *blk, int len) {
    if (blk == NULL || len < BLK_CRC_LEN)
        return 0;

    int data_len = len - BLK_CRC_LEN;
    uint32_t want = (uint32_t)blk[data_len]
                  | ((uint32_t)blk[data_len + 1] << 8)
                  | ((uint32_t)blk[data_len + 2] << 16)
                  | ((uint32_t)blk[data_len + 3] << 24);

    /* 只对数据区重算，块尾 4 字节校验值不参与计算 */
    return blk_sum(blk, data_len) == want;
}
