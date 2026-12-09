#include <stddef.h>
/* 文件锁：区间锁，记录起止与类型。 */
typedef struct { int start; int len; int type; int pid; int used; } flent_t;
typedef struct { flent_t e[8]; } fltab_t;
void fl_init(fltab_t *t);
int  fl_lock(fltab_t *t, int start, int len, int type, int pid);
int  fl_unlock(fltab_t *t, int start, int len, int pid);
int  fl_conflict(const fltab_t *t, int start, int len, int type);
