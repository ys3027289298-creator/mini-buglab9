#include <stdio.h>
#include "txnconflict.h"
int main(void) {
    txtab_t t;
    txn_init(&t);
    txn_write(&t, 1, 5);
    txn_write(&t, 1, 5);
    printf("txnconflict: same txn same key conflict=%d (expect 0)\n", txn_conflict(&t, 1));
    return 0;
}
