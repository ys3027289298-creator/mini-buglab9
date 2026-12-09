#include "walflush.h"
#include <stdlib.h>
#include <string.h>

void wf_init(wf_t *w) {
    w->flushed = 0;
    w->written = 0;
    w->words = NULL;
    w->cap = 0;
}

/* 扩容位图以容纳 lsn。失败返回 0，调用方保持原状（宁可少报不可多报）。 */
static int wf_ensure(wf_t *w, unsigned lsn) {
    if (lsn <= w->cap) return 1;
    unsigned newcap = w->cap ? w->cap : 1024;
    while (newcap < lsn) {
        if (newcap > (1u << 31)) { newcap = lsn; break; }
        newcap *= 2;
    }
    size_t old_bytes = ((size_t)w->cap + 7) / 8;
    size_t new_bytes = ((size_t)newcap + 7) / 8;
    uint64_t *nw = realloc(w->words, new_bytes);
    if (!nw) return 0;
    memset((char *)nw + old_bytes, 0, new_bytes - old_bytes);
    w->words = nw;
    w->cap = newcap;
    return 1;
}

void wf_write(wf_t *w, unsigned lsn) {
    if (lsn == 0) return;
    if (!wf_ensure(w, lsn)) return; /* OOM：这条不算落盘，flush 不会越过它 */
    unsigned b = lsn - 1;
    w->words[b >> 6] |= (uint64_t)1 << (b & 63);
    if (lsn > w->written) w->written = lsn;
}

unsigned wf_flush(wf_t *w) {
    /* 从 flushed 起按 64 位字扫描连续置位前缀，遇到第一个空档即停。
     * 全部刷完的累计扫描量是 O(最大LSN/64)，单次远小于 1ms。 */
    size_t i = w->flushed;     /* [0, i) 对应的 LSN 已确认在盘上 */
    size_t limit = w->written; /* 只用扫到最大已写 LSN（bit 下标到 written-1） */
    while (i < limit) {
        unsigned off = (unsigned)(i & 63);
        uint64_t word = w->words[i >> 6] >> off;
        unsigned valid = 64 - off;
        unsigned run;
        if (word == 0) break; /* 下一条就是空档 */
        if (word == (~(uint64_t)0 >> off)) {
            run = valid; /* 本字剩余位全置位，跨字继续 */
        } else {
            run = (unsigned)__builtin_ctzll(~word);
        }
        i += run;
        if (run < valid) break; /* 空档在本字内 */
    }
    w->flushed = (unsigned)i; /* i 只增不减 */
    return w->flushed;
}

void wf_free(wf_t *w) {
    free(w->words);
    wf_init(w);
}
