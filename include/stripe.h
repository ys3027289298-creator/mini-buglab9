#include <stddef.h>
/* 条带化：按块号落到不同的条带。 */
int stripe_of(unsigned long blk, int nstripes);
int stripe_ok(unsigned long blk, int nstripes);
