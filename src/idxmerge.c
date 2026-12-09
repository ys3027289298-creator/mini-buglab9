#include "idxmerge.h"

/* 同键时按代取新：gen 大的那条胜出；gen 相同则取 b（后段）。 */
static ient_t pick_newer(ient_t x, ient_t y) {
    return x.gen > y.gen ? x : y;
}

int idx_merge(const ient_t *a, int na, const ient_t *b, int nb, ient_t *out, int cap) {
    int i = 0, j = 0, m = 0;
    while (i < na && j < nb && m < cap) {
        if (a[i].key < b[j].key) {
            out[m++] = a[i++];
        } else if (a[i].key > b[j].key) {
            out[m++] = b[j++];
        } else {
            /* 键相同：取新代，并把各自段内同键的重复条目一并折叠 */
            ient_t best = pick_newer(a[i++], b[j++]);
            while (i < na && a[i].key == best.key)
                best = pick_newer(best, a[i++]);
            while (j < nb && b[j].key == best.key)
                best = pick_newer(best, b[j++]);
            out[m++] = best;
        }
    }
    /* 收尾：跳过段内重复键，只保留新代那一条 */
    while (i < na && m < cap) {
        ient_t best = a[i++];
        while (i < na && a[i].key == best.key)
            best = pick_newer(best, a[i++]);
        out[m++] = best;
    }
    while (j < nb && m < cap) {
        ient_t best = b[j++];
        while (j < nb && b[j].key == best.key)
            best = pick_newer(best, b[j++]);
        out[m++] = best;
    }
    return m;
}
