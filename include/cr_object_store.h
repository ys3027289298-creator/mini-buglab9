#ifndef CR_OBJECT_STORE_H
#define CR_OBJECT_STORE_H

#include <stddef.h>

/*
 * 版本文件对象存储（本地目录后端，接口对应对象存储 PutObject/GetObject）。
 *
 * 布局：<root>/<bucket>/<object-key>，object-key 用 '/' 分段，
 * 例如 root/versions/key/1/ver/1.bin。写入走“临时文件 + fsync + rename”，
 * 读者永远看不到写一半的版本文件。
 */

#define CR_OS_PATH_MAX 512
#define CR_OS_KEY_MAX  256

enum {
    CR_OS_OK = 0,
    CR_OS_NOTFOUND = 1,
    CR_OS_ERR = -1
};

typedef struct {
    char root[CR_OS_PATH_MAX];
} cr_os_t;

/* 初始化（创建 root）。root 非空。返回 CR_OS_OK / CR_OS_ERR。 */
int cr_os_init(cr_os_t *os, const char *root);

const char *cr_os_root(const cr_os_t *os);

/*
 * 校验对象键：只允许字母数字、'_'、'-'、'.' 与 '/' 分段；
 * 禁止空键、前导 '/'、"."/".." 段，杜绝路径穿越。
 * 合法返回 1，非法返回 0。
 */
int cr_os_key_valid(const char *object);

/* 写对象（覆盖写为原子替换）。data/len 为版本文件字节内容。 */
int cr_os_put(cr_os_t *os, const char *bucket, const char *object,
              const void *data, size_t len);

/*
 * 读对象：成功返回 CR_OS_OK，*out 为 malloc 的缓冲（调用者 free），
 * *out_len 为字节数；对象不存在返回 CR_OS_NOTFOUND；其他错误 CR_OS_ERR。
 * 缓冲末尾额外补一个 NUL，便于按文本处理。
 */
int cr_os_get(const cr_os_t *os, const char *bucket, const char *object,
              void **out, size_t *out_len);

/* 对象是否存在（普通文件）。 */
int cr_os_exists(const cr_os_t *os, const char *bucket, const char *object);

/* 删除对象；不存在按成功处理。 */
int cr_os_remove(cr_os_t *os, const char *bucket, const char *object);

/* 递归删除整个 root（验收/测试清理用）。 */
int cr_os_erase_root(cr_os_t *os);

#endif /* CR_OBJECT_STORE_H */
