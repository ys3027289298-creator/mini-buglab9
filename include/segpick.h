#include <stddef.h>
/* 日志段选择：按剩余空间与热度挑一段。
   约定：hot 为段的当前热度，正在写入的段热度最高；free 为剩余空间。 */
typedef struct { int free; int hot; } seg_t;
/* 在 free>0 的空闲段中返回 hot 最小（最冷）段的下标；
   平手时取最小下标；没有空闲段（或 n<=0）时返回 -1。
   调用方拿到下标后须立刻把该段标记为非空闲（free<=0），
   保证该段不会再被其他写者选中。 */
int seg_pick(const seg_t *s, int n);
