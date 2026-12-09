#ifndef CR_REPO_H
#define CR_REPO_H

#include "consread.h"
#include "cr_object_store.h"
#include "cr_version_table.h"

/*
 * 版本仓库（服务端读路径使用的组装层）：
 *
 *   写一个版本：
 *     1) 版本文件（值的字节内容）原子写入对象存储 <dir>/objects/<bucket>/...；
 *     2) 版本表 <dir>/version_table.dat 追加一行 (key,ver,val,object) 并 fsync；
 *     3) 更新服务端内存中的一致性读索引 crtab_t（热读路径，<=50ns）。
 *   读一个版本：
 *     - 在线一致性读走 cr_get（内存版本索引，只读快照语义）；
 *     - cr_repo_read_blob_int 走对象存储取回版本文件，用于冷读/校验/重启核对。
 *   打开仓库时重放版本表重建内存索引，因此进程重启后按版本仍能读到当时的值。
 */

#define CR_REPO_BUCKET "versions"

typedef struct {
    char dir[CR_OS_PATH_MAX];
    crtab_t mem;
    cr_vt_t vt;
    cr_os_t os;
    int opened;
} cr_repo_t;

/* 打开/创建仓库目录并重放版本表。返回 CR_VT_OK(0) 或负错误码。 */
int cr_repo_open(cr_repo_t *r, const char *dir);

/* 关闭版本表并释放内存索引（对象存储句柄无需关闭）。 */
void cr_repo_close(cr_repo_t *r);

/* 写一个 int 版本：对象文件 + 版本表行 + 内存索引，三者按序完成。 */
int cr_repo_put_int(cr_repo_t *r, int key, unsigned ver, int val);

/* 服务端在线读路径：按版本一致性读（即 cr_get）。命中 1，不存在 0。 */
int cr_repo_get_int(const cr_repo_t *r, int key, unsigned ver, int *val);

/* 从对象存储读取该版本文件并解码为 int（小端 4 字节）。命中 1，不存在 0。 */
int cr_repo_read_blob_int(const cr_repo_t *r, int key, unsigned ver, int *val);

/* 列出版本（透传 cr_list）。 */
int cr_repo_list(const cr_repo_t *r, int key, unsigned *vers, int *vals, int max);

/* 生成对象键：key/<key>/ver/<ver>.bin，写入 out（至少 CR_VT_OBJECT_MAX 字节）。 */
void cr_repo_object_key(int key, unsigned ver, char *out, size_t outsz);

#endif /* CR_REPO_H */
