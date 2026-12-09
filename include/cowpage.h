#include <stddef.h>
/* 写时复制：共享页在写之前先分裂。 */
typedef struct { int ref; int dirty; int val; } cow_t;
void cow_init(cow_t *c, int val);
int  cow_write(cow_t *c, int val);
int  cow_get(const cow_t *c);
