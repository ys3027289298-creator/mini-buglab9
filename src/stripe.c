#include "stripe.h"
#include <string.h>

int stripe_of(unsigned long blk, int nstripes) {
    /* 单条带（n==1）时所有块都落 0 号条带；n<=0 是非法配置，
     * 同样按单条带兜底。任何情况下都不用 0 做取模除数，
     * 避免 nstripes 为一时 SIGFPE（整数除零）。 */
    if (nstripes <= 1) return 0;
    return (int)(blk % (unsigned long)nstripes);
}

int stripe_ok(unsigned long blk, int nstripes) {
    if (nstripes <= 0) return 0;
    int s = stripe_of(blk, nstripes);
    return s >= 0 && s < nstripes;
}

int stripe_init(stripe_tab_t *t, int nstripes) {
    if (!stripe_config(t, nstripes)) return 0;
    return 1;
}

int stripe_config(stripe_tab_t *t, int nstripes) {
    if (t == NULL || nstripes < 1 || nstripes > STRIPE_MAX) return 0;
    /* 先记下新值再清零，保证改动对后续写入立刻生效。 */
    t->nstripes = nstripes;
    memset(t->count, 0, sizeof(t->count));
    return 1;
}

int stripe_place(stripe_tab_t *t, unsigned long blk) {
    if (t == NULL || t->nstripes < 1) return -1;
    int s = stripe_of(blk, t->nstripes);
    t->count[s]++;
    return s;
}

unsigned long stripe_count(const stripe_tab_t *t, int idx) {
    if (t == NULL || idx < 0 || idx >= t->nstripes) return 0;
    return t->count[idx];
}
