#include <stdio.h>
#include "cowpage.h"
int main(void) {
    cow_t a;
    cow_init(&a, 100);
    cow_t b = a;
    cow_write(&a, 200);
    printf("cowpage: a=%d b=%d (b must stay 100)\n", cow_get(&a), cow_get(&b));
    return 0;
}
