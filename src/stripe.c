#include "stripe.h"
int stripe_of(unsigned long blk, int nstripes) {
    /* nstripes 为一时除零 */
    return (int)(blk % (unsigned)nstripes);
}
int stripe_ok(unsigned long blk, int nstripes) {
    int s = stripe_of(blk, nstripes);
    return s >= 0 && s < nstripes;
}
