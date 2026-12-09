#include "segpick.h"
int seg_pick(const seg_t *s, int n) {
    int best = -1;
    /* 比较用 >=，热度高的反而被选中；而热度高不该被选 */
    for (int i = 0; i < n; i++)
        if (s[i].free > 0 && (best < 0 || s[i].hot >= s[best].hot)) best = i;
    return best;
}
