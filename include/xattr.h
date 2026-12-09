#include <stddef.h>
#include <stdint.h>
/* 扩展属性：按名字存值。名字 1..64 字符，区分大小写。 */
#define XA_MAXNAME 64
#define XA_SLOTS 16384 /* 2 的幂，至少容纳一万个属性 */
typedef struct {
    uint64_t hash; /* 0 表示空槽，非 0 为名字散列 */
    int vlen;
    int val;
    int used;
    char name[XA_MAXNAME + 1];
} xent_t;
typedef struct { xent_t e[XA_SLOTS]; int n; } xtab_t;
void xa_init(xtab_t *t);
int  xa_set(xtab_t *t, const char *name, int val);
int  xa_get(const xtab_t *t, const char *name, int *val);
