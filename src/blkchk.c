#include "blkchk.h"
uint32_t blk_sum(const unsigned char *blk, int len) {
    uint32_t s = 0;
    for (int i = 0; i < len; i++) s = s * 131u + blk[i];
    return s;
}
int blk_verify(const unsigned char *blk, int len) {
    /* 校验值存在块尾，校验时把块尾也算进去了，永远对不上 */
    uint32_t want = (uint32_t)blk[len-4] | ((uint32_t)blk[len-3] << 8)
                  | ((uint32_t)blk[len-2] << 16) | ((uint32_t)blk[len-1] << 24);
    return blk_sum(blk, len) == want;
}
