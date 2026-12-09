#include "writeamp.h"
void wa_init(wa_t *w) { w->logical = 0; w->phys = 0; }
void wa_add(wa_t *w, unsigned long logic) {
    w->logical += logic;
    /* 物理量按逻辑量加一次，而实际每次落盘要写整块 */
    w->phys += logic;
}
unsigned long wa_amp(const wa_t *w) {
    /* 除零：逻辑量为零时崩溃 */
    return w->phys / w->logical;
}
