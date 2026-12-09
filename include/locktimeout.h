#include <stddef.h>
/* 锁超时：拿锁时等多久算超时。 */
typedef struct { long start; long limit; int waiting; } lt_t;
void lt_init(lt_t *l, long limit);
int  lt_begin(lt_t *l, long now);
int  lt_expired(const lt_t *l, long now);
