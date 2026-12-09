#include <stdio.h>
#include "stripe.h"
int main(void) {
    setbuf(stdout, NULL);
    printf("stripe: blk=17 n=4 -> %d\n", stripe_of(17, 4));
    printf("stripe: blk=17 n=1 -> %d\n", stripe_of(17, 1));
    return 0;
}
