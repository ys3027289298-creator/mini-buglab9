#include <stddef.h>
/* 日志段选择：按剩余空间与热度挑一段。 */
typedef struct { int free; int hot; } seg_t;
/* 返回被选中的下标，全部满返回 -1 */
int seg_pick(const seg_t *s, int n);
