#include <stddef.h>
#include <stdint.h>
/* 块校验：每块算一个校验值，落到块尾。 */
int blk_verify(const unsigned char *blk, int len);
uint32_t blk_sum(const unsigned char *blk, int len);
