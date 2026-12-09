#include "locktimeout.h"
#include <limits.h>

void lt_init(lt_t *l, long limit) {
    l->start = 0;
    l->limit = limit;
    l->deadline = 0;
    l->waiting = 0;
}

int lt_begin(lt_t *l, long now) {
    l->start = now;
    /* 计算超时线 start + limit。有符号 long 加法溢出是未定义行为，
     * 这里先做边界检查，溢出时把超时线夹到 long 端点，保证判据始终良定义。 */
    if (l->limit >= 0) {
        l->deadline = (now <= LONG_MAX - l->limit) ? now + l->limit : LONG_MAX;
    } else {
        l->deadline = (now >= LONG_MIN - l->limit) ? now + l->limit : LONG_MIN;
    }
    l->waiting = 1;
    return 1;
}

int lt_expired(const lt_t *l, long now) {
    /* 到线即超时：等满（elapsed == limit，即 now == deadline）的那一刻
     * 就返回 1，不能用严格大于把线上的那一刻漏掉。
     * 函数体只有一次布尔比较，无调用、无系统调用、无锁，
     * 单次判定在十纳秒量级，可直接放进高频轮询循环。 */
    return l->waiting && now >= l->deadline;
}
