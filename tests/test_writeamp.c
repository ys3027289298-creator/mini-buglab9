#include <stdio.h>
#include "writeamp.h"
int main(void) {
    wa_t w;
    wa_init(&w);
    wa_add(&w, 100);
    printf("writeamp: amp=%lu (expect > 1)\n", wa_amp(&w));
    wa_init(&w);
    printf("writeamp: zero amp=%lu\n", wa_amp(&w));
    return 0;
}
