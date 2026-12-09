#include "dpath.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 内置服务端文件树 ------------------------------------------------- */

static dnode_t *make_node(dpath_tree_t *tree, dnode_t *parent, const char *name,
                          int is_dir, int *next_ino) {
    dnode_t *n = (dnode_t *)calloc(1, sizeof(dnode_t));
    if (n == NULL) return NULL;
    snprintf(n->name, sizeof(n->name), "%s", name);
    n->ino = (*next_ino)++;
    n->is_dir = is_dir;
    n->parent = parent;

    if (parent == NULL) {
        n->path = strdup("/");
    } else if (strcmp(parent->path, "/") == 0) {
        size_t L = strlen(name) + 2;
        n->path = (char *)malloc(L);
        if (n->path) snprintf(n->path, L, "/%s", name);
    } else {
        size_t L = strlen(parent->path) + 1 + strlen(name) + 1;
        n->path = (char *)malloc(L);
        if (n->path) snprintf(n->path, L, "%s/%s", parent->path, name);
    }
    if (n->path == NULL) { free(n); return NULL; }

    /* 挂到父节点的孩子链头部 */
    if (parent != NULL) {
        n->next_sibling = parent->first_child;
        parent->first_child = n;
    }

    /* 收入扁平路径表（借用 node->path，不重复持有字符串） */
    char **np = (char **)realloc(tree->paths, (tree->npaths + 1) * sizeof(char *));
    if (np != NULL) {
        tree->paths = np;
        tree->paths[tree->npaths++] = n->path;
    }
    return n;
}

static void add_file(dpath_tree_t *t, dnode_t *dir, const char *name, int *ino) {
    make_node(t, dir, name, 0, ino);
}

static dnode_t *add_dir(dpath_tree_t *t, dnode_t *parent, const char *name, int *ino) {
    return make_node(t, parent, name, 1, ino);
}

dpath_tree_t *dpath_tree_new(void) {
    dpath_tree_t *tree = (dpath_tree_t *)calloc(1, sizeof(dpath_tree_t));
    if (tree == NULL) return NULL;

    int next_ino = 1;
    tree->root = make_node(tree, NULL, "", 1, &next_ino); /* 根，路径 "/" */
    if (tree->root == NULL) { free(tree); return NULL; }

    dnode_t *srv   = add_dir(tree, tree->root, "srv", &next_ino);
    dnode_t *www   = add_dir(tree, srv, "www", &next_ino);
    add_file(tree, www, "index.html", &next_ino);
    add_file(tree, www, "app.js", &next_ino);
    add_file(tree, www, "style.css", &next_ino);
    dnode_t *assets = add_dir(tree, www, "assets", &next_ino);
    add_file(tree, assets, "logo.png", &next_ino);
    add_file(tree, assets, "banner.jpg", &next_ino);
    add_file(tree, assets, "app.min.js", &next_ino);

    /* /srv/f 下 2000 个数据文件：压测的主要路径空间 */
    dnode_t *fdir = add_dir(tree, srv, "f", &next_ino);
    for (int i = 0; i < 2000; ++i) {
        char nm[24];
        snprintf(nm, sizeof(nm), "f%06d.html", i);
        add_file(tree, fdir, nm, &next_ino);
    }

    dnode_t *data = add_dir(tree, tree->root, "data", &next_ino);
    dnode_t *logs = add_dir(tree, data, "logs", &next_ino);
    for (int i = 0; i < 64; ++i) {
        char nm[24];
        snprintf(nm, sizeof(nm), "app-%03d.log", i);
        add_file(tree, logs, nm, &next_ino);
    }

    dnode_t *etc   = add_dir(tree, tree->root, "etc", &next_ino);
    dnode_t *nginx = add_dir(tree, etc, "nginx", &next_ino);
    add_file(tree, nginx, "nginx.conf", &next_ino);
    dnode_t *confd = add_dir(tree, nginx, "conf.d", &next_ino);
    add_file(tree, confd, "site.conf", &next_ino);

    dnode_t *var  = add_dir(tree, tree->root, "var", &next_ino);
    dnode_t *vlog = add_dir(tree, var, "log", &next_ino);
    add_file(tree, vlog, "syslog", &next_ino);
    dnode_t *nlog = add_dir(tree, vlog, "nginx", &next_ino);
    add_file(tree, nlog, "access.log", &next_ino);
    add_file(tree, nlog, "error.log", &next_ino);

    /* /srv/www/files 下 500 个分片文件 */
    dnode_t *wfiles = add_dir(tree, www, "files", &next_ino);
    for (int i = 0; i < 500; ++i) {
        char nm[24];
        snprintf(nm, sizeof(nm), "p%05d.dat", i);
        add_file(tree, wfiles, nm, &next_ino);
    }

    return tree;
}

static void free_nodes(dnode_t *n) {
    if (n == NULL) return;
    dnode_t *c = n->first_child;
    while (c != NULL) {
        dnode_t *nx = c->next_sibling;
        free_nodes(c);
        free(c->path);
        free(c);
        c = nx;
    }
}

void dpath_tree_free(dpath_tree_t *tree) {
    if (tree == NULL) return;
    free(tree->paths); /* 只释放指针数组；字符串归各 node->path 所有 */
    free_nodes(tree->root);
    free(tree->root->path); /* 根节点自身及其路径 */
    free(tree->root);
    free(tree);
}

size_t dpath_path_count(const dpath_tree_t *tree) {
    return tree ? tree->npaths : 0;
}

const char *dpath_path_at(const dpath_tree_t *tree, size_t i) {
    if (tree == NULL || i >= tree->npaths) return NULL;
    return tree->paths[i];
}

/* ---- 路径解析（目录项缓存的服务端用法） -------------------------------- */

static dnode_t *find_child(const dnode_t *dir, const char *name, size_t len) {
    for (dnode_t *c = dir->first_child; c != NULL; c = c->next_sibling) {
        if (strlen(c->name) == len && strncmp(c->name, name, len) == 0) return c;
    }
    return NULL;
}

int dpath_resolve(dctab_t *dc, dpath_tree_t *tree, const char *path, int *ino) {
    if (dc == NULL || tree == NULL || path == NULL || ino == NULL) return -1;
    if (path[0] != '/') return -1;

    /* 1) 先查目录项缓存：键是完整文件路径 */
    int cached_ino = 0;
    if (dc_lookup(dc, path, &cached_ino)) {
        *ino = cached_ino;
        return 1;
    }

    /* 2) 未命中：沿服务端目录树逐段解析 */
    dnode_t *cur = tree->root;
    const char *p = path + 1;
    char comp[DP_NAME_MAX + 1];

    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0) {                 /* 双斜杠或结尾斜杠 */
            if (slash == NULL) break;
            p = slash + 1;
            continue;
        }
        if (len > DP_NAME_MAX) return -1;
        memcpy(comp, p, len);
        comp[len] = '\0';

        dnode_t *child = find_child(cur, comp, len);
        if (child == NULL) return -1;   /* ENOENT */
        cur = child;

        if (slash == NULL) break;
        p = slash + 1;
    }

    /* 3) 解析成功，把 路径 -> ino 放入目录项缓存（满了按 LRU 淘汰） */
    dc_add(dc, path, cur->ino);
    *ino = cur->ino;
    return 0;
}
