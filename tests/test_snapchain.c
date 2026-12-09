#include <stdio.h>
#include "snapchain.h"
int main(void) {
    static sct_t t;
    sc_init(&t);
    sc_put(&t, 10);
    sc_put(&t, 20);
    int v = 0;
    printf("snapchain: at1=%d val=%d (expect 10)\n", sc_at(&t, 1, &v), v);
    printf("snapchain: at2=%d val=%d (expect 20)\n", sc_at(&t, 2, &v), v);
    return 0;
}
