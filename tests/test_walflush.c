#include <stdio.h>
#include "walflush.h"
int main(void) {
    wf_t w;
    wf_init(&w);
    wf_write(&w, 10);
    wf_write(&w, 100);
    printf("walflush: flushed=%u (expect <= 100, gap 11..99 never flushed)\n", wf_flush(&w));
    return 0;
}
