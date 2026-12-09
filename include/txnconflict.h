#include <stddef.h>
/* 事务冲突：两个事务写同一个键时判冲突。 */
#define TXN 4
typedef struct { int txn; int key; int commit; } txrec_t;
typedef struct { txrec_t r[32]; int n; } txtab_t;
void txn_init(txtab_t *t);
int  txn_write(txtab_t *t, int txn, int key);
int  txn_commit(txtab_t *t, int txn);
int  txn_conflict(const txtab_t *t, int txn);
