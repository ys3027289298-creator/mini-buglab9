#include <stddef.h>
/* 文件锁：区间锁，记录起止与类型。 */
#define FL_RD 0            /* 读锁：与读锁共存，与写锁互斥 */
#define FL_WR 1            /* 写锁：与任何重叠锁互斥 */
#define FL_SLOTS 8         /* 锁表容量：同时存活的锁区间数 */
typedef struct { int start; int len; int type; int pid; int used; } flent_t;
typedef struct { flent_t e[FL_SLOTS]; } fltab_t;
void fl_init(fltab_t *t);
int  fl_lock(fltab_t *t, int start, int len, int type, int pid);
int  fl_unlock(fltab_t *t, int start, int len, int pid);
int  fl_conflict(const fltab_t *t, int start, int len, int type);
int  fl_holders(const fltab_t *t);   /* 当前存活的锁（持有者）数量 */
