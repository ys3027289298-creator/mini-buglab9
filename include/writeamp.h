#ifndef WRITEAMP_H
#define WRITEAMP_H

#include <stddef.h>
#include <unistd.h>

/*
 * 写放大统计 —— 服务端写入路径上的唯一计数入口。
 *
 * 两个原始计数是事实来源，放大比永远由它们相除得到：
 *     ratio = phys / logical
 *   logical：应用层提交的逻辑写入字节数；
 *   phys   ：写入路径真正落到盘上的字节数。
 * logical == 0 时没有写入，比值定义为 0.0（接口层用 has_traffic 标记），
 * 所有除法路径都先判零，绝不触发整数除零（SIGFPE / UBSan 报错）。
 *
 * 物理落盘模型（src/writeamp.c、server/wa_server.py、acceptance 基准共用
 * 同一份块帧格式，任何一侧都不允许另写一套口径）：
 *   块几何 block_size 为 B 时，长度 len 的一次写入切成
 *       nb = ceil(len / B) 个数据块；
 *   每个数据块在盘上占一个块帧：B 字节数据区（末块不足部分填零）
 *   加 WA_COMMIT_BYTES 字节提交记录（magic、块号、长度、CRC32 等）。
 *   该次写入实际落盘：
 *       physical = nb * (B + WA_COMMIT_BYTES)
 * 块越小，同样的逻辑量被切成越多块，每块都要付一份固定提交记录，
 * 放大比越高：B=512、len=512 时 physical=1536，ratio=3.0；
 * B 增大到 1MiB 时一次写入只有一个块帧，ratio 趋近 1。
 */

#define WA_COMMIT_BYTES 1024u                /* 每个数据块附带的提交记录字节数 */
#define WA_BLOCK_MIN    512u                /* 块大小扫描下限 */
#define WA_BLOCK_MAX    (1024u * 1024u)     /* 块大小扫描上限 1 MiB */
#define WA_BLOCK_DEFAULT 4096u              /* wa_init 的默认块几何 */

/* 块帧魔数与版本（提交记录前 4 字节）。 */
#define WA_FRAME_MAGIC0 'W'
#define WA_FRAME_MAGIC1 'A'
#define WA_FRAME_MAGIC2 'F'
#define WA_FRAME_VERSION 1u

typedef struct {
    unsigned long logical;   /* 累计逻辑写入字节数（原始计数 1） */
    unsigned long phys;     /* 累计实际落盘字节数（原始计数 2） */
    unsigned long writes;    /* 累计写入次数（wa_record 每次 +1） */
    unsigned long batches;    /* 累计批次数（wa_record_batch 每批 +1） */
    unsigned int  block_size;/* 当前块几何，供旧版 wa_add 使用 */
} wa_t;

/* 初始化计数器：两个原始计数清零，块几何取默认 4096。 */
void wa_init(wa_t *w);

/* 设置块几何；B==0 是非法几何，返回 0 且保持原配置不变。
 * 任意正块长都接受（模型对 B>=1 成立），题面验收扫描区间为 512..1MiB。 */
int wa_config(wa_t *w, unsigned int block_size);

/* 纯模型：长度 logical 的写入在 block_size 几何下实际落盘的字节数。
 * logical==0 返回 0；block_size==0 按 WA_BLOCK_DEFAULT 兜底，不做除零。 */
unsigned long wa_physical_for(unsigned long logical, unsigned int block_size);

/* 热路径：登记“一次写入”的两个实测计数。
 * 只做两次累加和 writes 计数，无除法、无锁、无系统调用，
 * 这就是题面“记录一次不超过二十纳秒”的计时对象。 */
void wa_record(wa_t *w, unsigned long logical_bytes, unsigned long physical_bytes);

/* 登记一整批：累加两个计数，batches +1、writes + n_writes。 */
void wa_record_batch(wa_t *w, unsigned long logical_bytes,
                     unsigned long physical_bytes, unsigned long n_writes);

/* 由两个原始计数直接算放大比（浮点）；logical==0 返回 0.0。 */
double wa_ratio_of(unsigned long logical, unsigned long physical);

/* 结构体累计口径的放大比；逻辑量为零时返回 0.0，不崩。 */
double wa_ratio(const wa_t *w);

/* 旧接口：记录一次逻辑写入。
 * 物理量不再照抄逻辑量，而是按当前块几何的真实块帧模型累计；
 * 未配置过块大小时 wa_init 给了 4096 的默认几何。 */
void wa_add(wa_t *w, unsigned long logic);

/* 旧接口：整数放大比（向下取整）。logical==0 时返回 0，不触发除零。
 * 需要小数比值的调用方请用 wa_ratio()。 */
unsigned long wa_amp(const wa_t *w);

/* 把一次写入按块帧格式实际写到文件描述符 fd（顺序追加）。
 * payload 为本次逻辑数据，len 为逻辑长度，block_size 为块几何。
 * 返回实际写出的字节数，恒等于 wa_physical_for(len, block_size)；
 * 出错返回 (unsigned long)-1。供 C 验收与服务端 FFI 共用同一格式实现。 */
unsigned long wa_frame_write(int fd, const void *payload,
                             unsigned long len, unsigned int block_size);

#endif /* WRITEAMP_H */
