/*
 * consread 分层与持久化验收：
 *   版本文件 -> 对象存储（目录后端，原子写）
 *   版本记录 -> 数据库版本表（追加帧 + CRC32 + fsync）
 *   服务端读路径 -> 内存一致性读索引 crtab_t（重放版本表重建）
 * 验证：写入后磁盘上确有版本文件与版本表；关闭重开同一目录后，
 * 按版本读到的值与写入历史一致，对象文件内容可解码；CRC32 符合标准向量。
 */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "consread.h"
#include "cr_repo.h"
#include "cr_test_util.h"

/* 递归删除临时数据目录（测试清理，不依赖 XSI nftw）。 */
static void rm_tree(const char *path) {
    DIR *d = opendir(path);
    if (d == NULL) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char p[600];
        if (snprintf(p, sizeof(p), "%s/%s", path, de->d_name) >= (int)sizeof(p)) continue;
        struct stat st;
        if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) rm_tree(p);
        else unlink(p);
    }
    closedir(d);
    rmdir(path);
}

int main(void) {
    printf("======== consread layers: version table + object store + replay ========\n");

    CR_CHECK(cr_crc32("123456789", 9) == 0xCBF43926u, "CRC32 IEEE standard vector");

    char tmpl[] = "/tmp/cr-layers-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CR_CHECK(dir != NULL, "mkdtemp temp data dir");
    if (dir == NULL) return 2;
    printf("  data dir: %s\n", dir);

    cr_repo_t r;
    int rc = cr_repo_open(&r, dir);
    CR_CHECK(rc == CR_VT_OK, "cr_repo_open fresh");
    if (rc == CR_VT_OK) {
        CR_CHECK(cr_repo_put_int(&r, 1, 1, 100) == 0, "repo put k1 v1=100");
        CR_CHECK(cr_repo_put_int(&r, 1, 2, 200) == 0, "repo put k1 v2=200");
        CR_CHECK(cr_repo_put_int(&r, 1, 3, 300) == 0, "repo put k1 v3=300");
        CR_CHECK(cr_repo_put_int(&r, 2, 1, -7) == 0, "repo put k2 v1=-7");
        CR_CHECK(cr_repo_put_int(&r, 3, 500000, 777) == 0, "repo put k3 v500000=777 (sparse)");

        int v = 0;
        CR_CHECK(cr_repo_get_int(&r, 1, 1, &v) == 1 && v == 100, "online read v1=100");
        CR_CHECK(cr_repo_get_int(&r, 1, 2, &v) == 1 && v == 200, "online read v2=200");
        CR_CHECK(cr_repo_get_int(&r, 1, 3, &v) == 1 && v == 300, "online read v3=300");
        CR_CHECK(cr_repo_get_int(&r, 2, 1, &v) == 1 && v == -7, "negative value preserved");
        CR_CHECK(cr_repo_get_int(&r, 3, 500000, &v) == 1 && v == 777, "sparse big version read");
        CR_CHECK(cr_repo_get_int(&r, 1, 999, &v) == 0, "missing version misses");

        /* 版本文件确实进了对象存储，且内容是 4 字节小端整数。 */
        char obj[CR_VT_OBJECT_MAX];
        cr_repo_object_key(1, 1, obj, sizeof(obj));
        CR_CHECK(cr_os_exists(&r.os, CR_REPO_BUCKET, obj), "version object file exists");
        cr_repo_object_key(3, 500000, obj, sizeof(obj));
        CR_CHECK(cr_os_exists(&r.os, CR_REPO_BUCKET, obj), "big-version object file exists");
        CR_CHECK(cr_repo_read_blob_int(&r, 1, 1, &v) == 1 && v == 100,
                 "object blob decodes to v1 value");
        CR_CHECK(cr_repo_read_blob_int(&r, 3, 500000, &v) == 1 && v == 777,
                 "object blob decodes sparse big version");

        /* 版本表文件落盘且有文件头+至少一行帧。 */
        char vtpath[CR_OS_PATH_MAX + 32];
        snprintf(vtpath, sizeof(vtpath), "%s/version_table.dat", dir);
        struct stat st;
        CR_CHECK(stat(vtpath, &st) == 0 && st.st_size > 8 /* CR_VT 文件头 8B */,
                 "version_table.dat persisted with records");

        /* 按版本列出历史，升序。 */
        unsigned vers[8];
        int vals[8];
        int n = cr_repo_list(&r, 1, vers, vals, 8);
        CR_CHECK(n == 3, "list returns 3 versions for key1");
        CR_CHECK(n == 3 && vers[0] == 1 && vers[1] == 2 && vers[2] == 3 &&
                 vals[0] == 100 && vals[1] == 200 && vals[2] == 300,
                 "list sorted by version with correct values");

        cr_stats_t cs;
        cr_stats(&r.mem, &cs);
        CR_CHECK(cs.versions == 5, "engine counts 5 version rows");
        printf("  before close: versions=%llu dense_keys=%llu sparse_keys=%llu "
               "table_bytes=%lld\n",
               (unsigned long long)cs.versions, (unsigned long long)cs.dense_keys,
               (unsigned long long)cs.sparse_keys, (long long)st.st_size);

        cr_repo_close(&r);
    }

    /* 重新打开同一目录：版本表重放重建读索引，对象存储文件仍在。 */
    cr_repo_t r2;
    rc = cr_repo_open(&r2, dir);
    CR_CHECK(rc == CR_VT_OK, "reopen replays version table");
    if (rc == CR_VT_OK) {
        int v = 0;
        CR_CHECK(cr_repo_get_int(&r2, 1, 1, &v) == 1 && v == 100, "after restart v1=100");
        CR_CHECK(cr_repo_get_int(&r2, 1, 2, &v) == 1 && v == 200, "after restart v2=200");
        CR_CHECK(cr_repo_get_int(&r2, 1, 3, &v) == 1 && v == 300, "after restart v3=300");
        CR_CHECK(cr_repo_get_int(&r2, 2, 1, &v) == 1 && v == -7, "after restart negative");
        CR_CHECK(cr_repo_get_int(&r2, 3, 500000, &v) == 1 && v == 777,
                 "after restart sparse version");
        CR_CHECK(cr_repo_get_int(&r2, 1, 4, &v) == 0, "after restart missing still misses");
        CR_CHECK(cr_repo_read_blob_int(&r2, 1, 2, &v) == 1 && v == 200,
                 "after restart object blob readable");
        cr_stats_t cs;
        cr_stats(&r2.mem, &cs);
        CR_CHECK(cs.versions == 5, "replayed engine has all 5 rows");
        cr_repo_close(&r2);
    }

    rm_tree(dir);
    return cr_report_summary("test_consread_layers");
}
