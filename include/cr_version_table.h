#ifndef CR_VERSION_TABLE_H
#define CR_VERSION_TABLE_H

#include <stddef.h>

/*
 * 数据库版本表（version table）的本地持久化实现：
 * 每个版本一行，追加写入 <path>（默认 version_table.dat），帧带 CRC32；
 * 打开时按序重放，把版本记录重建进服务端内存一致读索引。
 *
 * 行内保存重建热路径所需的 (key, ver, val) 与版本文件在对象存储中的
 * 对象键 object；版本文件本身的字节内容在对象存储里（见 cr_object_store）。
 */

#define CR_VT_OBJECT_MAX 256
#define CR_VT_PATH_MAX   512

enum {
    CR_VT_OK = 0,
    CR_VT_CORRUPT = -1,   /* CRC/帧长度错误 */
    CR_VT_IO = -2,
    CR_VT_EINVAL = -3
};

typedef struct {
    int key;
    unsigned ver;
    int val;                 /* 该版本当时的整数值（重放进 cr_get 索引） */
    unsigned long long blob_len;
    char object[CR_VT_OBJECT_MAX]; /* 对象存储键，如 key/1/ver/1.bin */
} cr_vt_row_t;

typedef struct {
    char path[CR_VT_PATH_MAX];
    void *fp; /* FILE*，对头文件隐藏 stdio */
    unsigned long long count;
} cr_vt_t;

/* 打开（不存在则创建并写文件头），可追加。 */
int cr_vt_open(cr_vt_t *vt, const char *path);

/* 追加一行（帧 + CRC + flush + fsync）。 */
int cr_vt_append(cr_vt_t *vt, const cr_vt_row_t *row);

/* 关闭。 */
int cr_vt_close(cr_vt_t *vt);

/*
 * 顺序重放整个版本表；每解析出一行调用 on_row(ctx,row)。
 * 回调返回非 0 会中止重放并把该值作为返回值。
 * 文件末尾的半帧（写入中途崩溃）按 EOF 容忍处理；完整帧 CRC 错返回 CR_VT_CORRUPT。
 */
int cr_vt_replay(const char *path, void *ctx,
                 int (*on_row)(void *ctx, const cr_vt_row_t *row));

/* CRC32（IEEE 802.3 多项式），供帧校验与测试向量使用。 */
unsigned int cr_crc32(const void *data, size_t len);

#endif /* CR_VERSION_TABLE_H */
