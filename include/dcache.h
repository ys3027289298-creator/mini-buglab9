#ifndef DCACHE_H
#define DCACHE_H

#include <stddef.h>
#include <stdint.h>

/*
 * 目录项缓存（dentry cache）
 *
 * 修复前：表满后 dc_add() 固定覆盖最后一格 e[DC-1]，dc_lookup() 虽然维护
 * tick 却从不参与淘汰 —— 等价于与冷热无关的槽位覆盖（伪 FIFO）。压测中刚被
 * 反复查询的最早条目照样被挤掉，命中率从约 90% 跌到 30%。
 *
 * 修复后：
 *   - 哈希桶 + 桶内双链，按名字 O(1) 定位；
 *   - 每条目同时挂在一条 LRU 双链上，表头是最近使用（MRU），表尾最久未用（LRU）；
 *   - 命中查询把条目移到表头并累加 hits（前端按接口显示的命中次数）；
 *   - 满表新增时只淘汰 LRU 表尾，刚查过的条目位于表头一侧，不会被挤掉；
 *   - 容量可在 16 .. 1_000_000 之间任意配置，热路径全部 O(1)。
 *
 * 布局注意：dcent_t 的热字段刻意控制在一个 64 字节缓存行内（name[32] 与
 * 计数/链指针相邻），以满足单次查询 <=25ns、单次加入 <=20ns 的预算。
 *
 * 线程约定：本缓存不是线程安全的；服务端多线程使用时由外层加锁
 * （server/dcache_server.py 用一把 RLock 串行化所有调用）。
 */

#define DC 16              /* dc_init() 的默认容量，保持旧接口语义 */
#define DC_NAME_MAX 31     /* 键（文件路径 / 目录项名）最大有效长度，与旧版一致 */
#define DC_CAP_MAX 1000000u

/*
 * 单个目录项：键 + inode + 命中次数 + 哈希/LRU 链槽位下标。
 * 刻意布局为 64 字节（一槽一个缓存行）：name[32] 与全部热字段同在一行，
 * 配合 aligned_alloc(64) 让微基准的热工作集全部落在 L1/L2。
 */
typedef struct dcent {
    char     name[DC_NAME_MAX + 1]; /* 始终以 '\0' 结尾（32 字节） */
    int      ino;                   /* 解析出的 inode 号 */
    uint32_t hits;                  /* 成功查询次数（前端每条命中次数） */
    uint32_t hash;                  /* 键的完整哈希，淘汰时直接取桶 */
    int32_t  lru_prev, lru_next;   /* LRU 双链下标，-1 表示端点 */
    int32_t  h_next;                /* 哈希桶单链下标，-1 表示链尾 */
    uint32_t reserved[2];           /* 填充到 64 字节 */
} dcent_t;

typedef struct dc_stats {
    uint64_t lookups;    /* dc_lookup 调用次数 */
    uint64_t hits;       /* 命中次数 */
    uint64_t misses;     /* 未命中次数 */
    uint64_t adds;       /* dc_add/dc_restore 调用次数 */
    uint64_t inserts;    /* 其中真正新插入的条数 */
    uint64_t updates;    /* 其中键已存在、只更新 ino 并触达的次数 */
    uint64_t evictions;  /* 满表淘汰条数 */
    uint32_t size;       /* 当前条数 */
    uint32_t capacity;   /* 容量 */
} dc_stats_t;

/*
 * 缓存表本体。调用方既可以在栈/静态区分配 dctab_t 后用 dc_init*() 初始化，
 * 也可以用 dc_create() 在堆上创建、dc_free() 释放（供 ctypes/服务端使用）。
 */
typedef struct dctab {
    dcent_t *e;          /* cap 个槽位 */
    int32_t *bucket;     /* nbuckets 个桶头下标，空桶为 -1 */
    uint32_t cap;        /* 最大条目数 */
    uint32_t mask;       /* nbuckets - 1（nbuckets 为 2 的幂） */
    uint32_t n;          /* 当前条目数 */
    int32_t  lru_head;   /* MRU 槽位下标 */
    int32_t  lru_tail;   /* LRU 槽位下标 */
    uint64_t now;        /* 单调触达序号，调试/观测用 */
    dc_stats_t st;
} dctab_t;

/* 快照行：name 指针指向缓存内部，仅在下次变更前有效。24 字节。 */
typedef struct dc_row {
    const char *name;
    int         ino;
    /* 4 字节填充 */
    uint64_t    hits;
} dc_row_t;

/* 旧接口：默认容量 DC=16 */
void dc_init(dctab_t *t);

/* 指定容量初始化；cap 收敛到 [1, DC_CAP_MAX]。成功返回 1，分配失败返回 0 */
int  dc_init_cap(dctab_t *t, uint32_t cap);

/* 释放 dc_init* 分配的内部数组（t 本身由调用方持有） */
void dc_destroy(dctab_t *t);

/* 堆上创建/释放，便于其他语言通过 ABI 调用 */
dctab_t *dc_create(uint32_t cap);
void     dc_free(dctab_t *t);

/* 清空全部条目与统计（容量保留） */
void dc_reset(dctab_t *t);

/*
 * 按名字查目录项。命中时：hits++、now 前进、条目移到 LRU 表头，
 * 并把 ino 写入 *ino。命中返回 1，未命中返回 0（*ino 不修改）。
 */
int dc_lookup(dctab_t *t, const char *name, int *ino);

/*
 * 加入/更新一个目录项。键不存在且表满时淘汰 LRU 表尾。
 * 返回 1 表示新插入，0 表示键已存在（更新 ino 并触达）。
 * 键长超过 DC_NAME_MAX 时安全截断（保证 NUL 结尾）。
 */
int dc_add(dctab_t *t, const char *name, int ino);

/*
 * 从数据库暖启动恢复一条记录：携带历史命中次数 hits，按普通插入进入 LRU。
 * 计入 inserts/adds，但不计入 lookup 命中。
 */
int dc_restore(dctab_t *t, const char *name, int ino, uint64_t hits);

uint32_t dc_size(const dctab_t *t);
uint32_t dc_capacity(const dctab_t *t);
void     dc_get_stats(const dctab_t *t, dc_stats_t *out);
double   dc_hit_rate(const dctab_t *t); /* hits / lookups，无查询时返回 0 */

/*
 * 把当前条目按 LRU 从 MRU 到 LRU 顺序写入 rows（最多 max 行），
 * 返回实际写入行数。用于 API/落库快照。
 */
uint32_t dc_snapshot(const dctab_t *t, dc_row_t *rows, uint32_t max);

/* 遍历回调，顺序同 dc_snapshot；回调返回非 0 可提前停止。返回遍历条数 */
uint32_t dc_foreach(const dctab_t *t, int (*fn)(void *ctx, const dc_row_t *row), void *ctx);

#endif /* DCACHE_H */
