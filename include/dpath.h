#ifndef DPATH_H
#define DPATH_H

#include <stddef.h>
#include "dcache.h"

/*
 * 服务端文件路径层：把目录项缓存用在文件路径解析上。
 *
 * 内置一棵模拟服务端目录树（/srv/www、/srv/f 下数千个文件、
 * /data/logs、/etc/nginx、/var/log 等），dpath_resolve() 解析绝对路径时
 * 先查 dcache（键 = 完整路径 -> ino），命中直接返回；未命中才沿目录树
 * 逐段查找，成功后把结果写入 dcache。这样压测流量与真实服务端
 * “按文件路径查目录项”的用法一致，前端看到的每条命中次数也来自该缓存。
 */

#define DP_NAME_MAX 63

typedef struct dnode {
    char          name[DP_NAME_MAX + 1]; /* 目录项名（单段） */
    char         *path;                  /* 绝对路径（dcache 键） */
    int           ino;
    int           is_dir;
    struct dnode *parent;
    struct dnode *first_child;
    struct dnode *next_sibling;
} dnode_t;

typedef struct dpath_tree {
    dnode_t  *root;
    char    **paths;   /* 所有节点绝对路径的扁平表，便于流量生成 */
    size_t    npaths;
} dpath_tree_t;

/* 构建内置服务端文件树（约 2.1k 个路径）；失败返回 NULL */
dpath_tree_t *dpath_tree_new(void);
void          dpath_tree_free(dpath_tree_t *tree);

/*
 * 用 dcache 解析绝对路径。
 * 返回 1：缓存命中（dcache 已记录一次 hits）；
 * 返回 0：本次沿树解析成功并已填入缓存；
 * 返回 -1：路径不存在（或参数非法）。
 * 成功时 *ino 写入目标 inode。
 */
int dpath_resolve(dctab_t *dc, dpath_tree_t *tree, const char *path, int *ino);

/* 扁平路径表访问（供压测/API 流量生成） */
size_t        dpath_path_count(const dpath_tree_t *tree);
const char   *dpath_path_at(const dpath_tree_t *tree, size_t i);

#endif /* DPATH_H */
