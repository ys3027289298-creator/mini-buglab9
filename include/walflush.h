#include <stddef.h>
#include <stdint.h>
/* 日志刷盘：按序号刷，返回刷到哪。
 * 不变量：
 *  - flushed 只增不减；
 *  - 只有连续落盘的前缀才会被报成已刷（未落盘的记录绝不计入）；
 *  - flush 返回后，[1, flushed] 的每条记录都已在盘上，
 *    恢复条数恒等于 flushed。
 * 写入可以乱序；乱序只推迟前缀推进，不破坏上述不变量。 */
typedef struct {
    unsigned flushed;   /* 已刷位置：<= flushed 的 LSN 全部落盘 */
    unsigned written;   /* 见过的最大 LSN（仅用于界定扫描范围） */
    uint64_t *words;    /* 位图：bit (lsn-1) 置位表示该 LSN 已落盘 */
    unsigned cap;       /* 位图容量（可表示的最大 LSN） */
} wf_t;
void wf_init(wf_t *w);
void wf_write(wf_t *w, unsigned lsn);
unsigned wf_flush(wf_t *w);
void wf_free(wf_t *w);
