#include "cr_repo.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cr_repo_object_key(int key, unsigned ver, char *out, size_t outsz) {
    if (out == NULL || outsz == 0) return;
    snprintf(out, outsz, "key/%d/ver/%u.bin", key, ver);
}

static void encode_i32_le(unsigned char *p, int v) {
    uint32_t u = (uint32_t)v;
    for (int i = 0; i < 4; i++) p[i] = (unsigned char)((u >> (8 * i)) & 0xffu);
}

static int decode_i32_le(const unsigned char *p) {
    uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                 ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return (int)u;
}

static int replay_row(void *ctx, const cr_vt_row_t *row) {
    cr_repo_t *r = (cr_repo_t *)ctx;
    /* 版本表是事实来源：重放每行重建服务端读路径的内存版本索引。 */
    if (!cr_put(&r->mem, row->key, row->val, row->ver)) return -1;
    return 0;
}

int cr_repo_open(cr_repo_t *r, const char *dir) {
    if (r == NULL || dir == NULL || dir[0] == '\0') return CR_VT_EINVAL;
    memset(r, 0, sizeof(*r));
    if (strlen(dir) >= CR_OS_PATH_MAX) return CR_VT_EINVAL;
    snprintf(r->dir, sizeof(r->dir), "%s", dir);

    char osdir[CR_OS_PATH_MAX + 16];
    snprintf(osdir, sizeof(osdir), "%s/objects", r->dir);
    if (cr_os_init(&r->os, osdir) != CR_OS_OK) return CR_VT_IO;

    char vtpath[CR_OS_PATH_MAX + 32];
    snprintf(vtpath, sizeof(vtpath), "%s/version_table.dat", r->dir);
    if (cr_vt_open(&r->vt, vtpath) != CR_VT_OK) return CR_VT_IO;

    cr_init(&r->mem);
    int rc = cr_vt_replay(vtpath, r, replay_row);
    if (rc != CR_VT_OK) {
        cr_vt_close(&r->vt);
        cr_destroy(&r->mem);
        return rc;
    }
    r->opened = 1;
    return CR_VT_OK;
}

void cr_repo_close(cr_repo_t *r) {
    if (r == NULL) return;
    if (r->opened) {
        cr_vt_close(&r->vt);
        cr_destroy(&r->mem);
        r->opened = 0;
    }
}

int cr_repo_put_int(cr_repo_t *r, int key, unsigned ver, int val) {
    if (r == NULL || !r->opened) return -1;

    char object[CR_VT_OBJECT_MAX];
    cr_repo_object_key(key, ver, object, sizeof(object));

    /* 1) 版本文件进对象存储（4 字节小端整数即该版本的文件内容）。 */
    unsigned char blob[4];
    encode_i32_le(blob, val);
    if (cr_os_put(&r->os, CR_REPO_BUCKET, object, blob, sizeof(blob)) != CR_OS_OK)
        return -2;

    /* 2) 版本记录落数据库版本表。 */
    cr_vt_row_t row;
    memset(&row, 0, sizeof(row));
    row.key = key;
    row.ver = ver;
    row.val = val;
    row.blob_len = sizeof(blob);
    snprintf(row.object, sizeof(row.object), "%s", object);
    if (cr_vt_append(&r->vt, &row) != CR_VT_OK) return -3;

    /* 3) 更新服务端读路径的内存一致读索引（旧版本槽位不受影响）。 */
    if (!cr_put(&r->mem, key, val, ver)) return -4;
    return 0;
}

int cr_repo_get_int(const cr_repo_t *r, int key, unsigned ver, int *val) {
    if (r == NULL || !r->opened) return -1;
    return cr_get(&r->mem, key, ver, val);
}

int cr_repo_read_blob_int(const cr_repo_t *r, int key, unsigned ver, int *val) {
    if (r == NULL || !r->opened || val == NULL) return -1;
    char object[CR_VT_OBJECT_MAX];
    cr_repo_object_key(key, ver, object, sizeof(object));
    void *buf = NULL;
    size_t len = 0;
    int rc = cr_os_get(&r->os, CR_REPO_BUCKET, object, &buf, &len);
    if (rc == CR_OS_NOTFOUND) return 0;
    if (rc != CR_OS_OK || buf == NULL || len < 4) {
        free(buf);
        return -1;
    }
    *val = decode_i32_le((const unsigned char *)buf);
    free(buf);
    return 1;
}

int cr_repo_list(const cr_repo_t *r, int key, unsigned *vers, int *vals, int max) {
    if (r == NULL || !r->opened) return 0;
    return cr_list(&r->mem, key, vers, vals, max);
}
