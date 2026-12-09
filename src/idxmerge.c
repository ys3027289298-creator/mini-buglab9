#include "idxmerge.h"
int idx_merge(const ient_t *a, int na, const ient_t *b, int nb, ient_t *out, int cap) {
    int i = 0, j = 0, m = 0;
    while (i < na && j < nb && m < cap) {
        if (a[i].key < b[j].key) out[m++] = a[i++];
        else if (a[i].key > b[j].key) out[m++] = b[j++];
        /* 同键时取了 a，没有按 gen 取新的 */
        else { out[m++] = a[i]; i++; j++; }
    }
    while (i < na && m < cap) out[m++] = a[i++];
    while (j < nb && m < cap) out[m++] = b[j++];
    return m;
}
