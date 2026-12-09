#include "segpick.h"
int seg_pick(const seg_t *s, int n) {
    int best = -1;
    /* 只在有剩余空间的段里挑，取热度最低（最冷）的一个：
       正在写的段热度最高，因此永远不会被挑中；
       严格小于使平手时保留最先扫描到的下标，选择结果确定。 */
    for (int i = 0; i < n; i++)
        if (s[i].free > 0 && (best < 0 || s[i].hot < s[best].hot)) best = i;
    return best;
}
