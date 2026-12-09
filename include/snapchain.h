#include <stddef.h>
/* 快照链：按序号取某个键在当时的值。
 *
 * 每次写入分配一个全局连续序号（从 1 开始，由计数器保证，
 * 块分裂、索引扩容都不影响序号的连续性）。
 * 版本记录按块链式追加，块满即分裂出新块接在链尾；
 * 每个键一条版本链（按序号升序，存放在连续版本区里），
 * 读路径为 哈希定位 + 链内二分，单次取为常数级缓存访问。
 *
 * sc_at 取到的是该序号当时的值：键在 <= seq 的最近一次写入。
 * 序号不存在（< 1、大于已分配序号、键在该序号前还没有版本）时取不到。 */
#define SC_BLK 1024 /* 每块的版本记录数，满了就分裂 */

typedef struct { int seq; int val; } scver_t;         /* 键的一个版本 */
typedef struct { int seq; int key; int val; } scnode_t; /* 快照链上的一环 */

typedef struct scblk {
    struct scblk *next;
    int len;
    scnode_t n[SC_BLK];
} scblk_t;

/* 单键版本链：版本在 arena[off, off+len)，cap 为 0 表示空槽 */
typedef struct { int key; unsigned off; int len; unsigned cap; } scchain_t;

typedef struct {
    scblk_t *head, *tail;   /* 快照链（写路径只往尾块追加） */
    int max_seq;            /* 已分配的最大序号 */
    scver_t *arena;         /* 所有键的版本区，链在区内整体搬迁 */
    unsigned aused, acap;
    scchain_t *slot;        /* 键 -> 版本链 的哈希索引 */
    int nslot, nkey;
} sct_t;

void sc_init(sct_t *t);
void sc_free(sct_t *t);
int  sc_put(sct_t *t, int key, int val);                /* 返回新序号(>=1)，失败 0 */
int  sc_at(const sct_t *t, int key, int seq, int *val); /* 1=取到，0=序号或键不存在 */
