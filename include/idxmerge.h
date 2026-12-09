#include <stddef.h>
/* 索引合并：两段升序索引并成一段，重复的取新。 */
typedef struct { int key; int off; int gen; } ient_t;
int idx_merge(const ient_t *a, int na, const ient_t *b, int nb, ient_t *out, int cap);
