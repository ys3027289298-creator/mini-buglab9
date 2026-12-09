#include <stdio.h>
#include <string.h>
#include "blkchk.h"
int main(void) {
    unsigned char blk[64];
    memset(blk, 0xAB, sizeof blk);
    uint32_t s = blk_sum(blk, 60);
    blk[60] = (unsigned char)(s & 0xFF); blk[61] = (unsigned char)((s >> 8) & 0xFF);
    blk[62] = (unsigned char)((s >> 16) & 0xFF); blk[63] = (unsigned char)((s >> 24) & 0xFF);
    printf("blkchk: verify=%d (expect 1)\n", blk_verify(blk, 64));
    return 0;
}
