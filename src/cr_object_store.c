#include "cr_object_store.h"

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int path_join3(char *out, size_t outsz, const char *a, const char *b, const char *c) {
    int n = snprintf(out, outsz, "%s/%s/%s", a, b, c);
    if (n < 0 || (size_t)n >= outsz) return -1;
    return 0;
}

/* 逐级创建目录，已存在视为成功。 */
static int mkdir_p(const char *path) {
    char tmp[CR_OS_PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
    return 0;
}

int cr_os_key_valid(const char *object) {
    if (object == NULL || object[0] == '\0' || object[0] == '/') return 0;
    if (strlen(object) >= CR_OS_KEY_MAX) return 0;
    /* 逐段检查，拒绝 "." / ".." 与空段（连续斜杠）。 */
    const char *seg = object;
    while (*seg) {
        const char *slash = strchr(seg, '/');
        size_t slen = slash ? (size_t)(slash - seg) : strlen(seg);
        if (slen == 0) return 0;
        if ((slen == 1 && seg[0] == '.') || (slen == 2 && seg[0] == '.' && seg[1] == '.'))
            return 0;
        for (size_t i = 0; i < slen; i++) {
            char c = seg[i];
            int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            if (!ok) return 0;
        }
        if (!slash) break;
        seg = slash + 1;
    }
    return 1;
}

int cr_os_init(cr_os_t *os, const char *root) {
    if (os == NULL || root == NULL || root[0] == '\0') return CR_OS_ERR;
    memset(os, 0, sizeof(*os));
    if (strlen(root) >= CR_OS_PATH_MAX) return CR_OS_ERR;
    snprintf(os->root, sizeof(os->root), "%s", root);
    if (mkdir_p(os->root) != 0) return CR_OS_ERR;
    return CR_OS_OK;
}

const char *cr_os_root(const cr_os_t *os) { return os ? os->root : ""; }

static int build_path(const cr_os_t *os, const char *bucket, const char *object,
                      char *path, size_t pathsz, char *dir, size_t dirsz) {
    if (os == NULL || bucket == NULL || object == NULL) return -1;
    if (!cr_os_key_valid(bucket) || strchr(bucket, '/') != NULL) return -1;
    if (!cr_os_key_valid(object)) return -1;
    if (path_join3(path, pathsz, os->root, bucket, object) != 0) return -1;
    if (dir != NULL) {
        snprintf(dir, dirsz, "%s", path);
        char *last = strrchr(dir, '/');
        if (last != NULL) *last = '\0';
    }
    return 0;
}

int cr_os_put(cr_os_t *os, const char *bucket, const char *object,
              const void *data, size_t len) {
    char path[CR_OS_PATH_MAX + CR_OS_KEY_MAX + 16];
    char dir[CR_OS_PATH_MAX + CR_OS_KEY_MAX + 16];
    char tmp[CR_OS_PATH_MAX + CR_OS_KEY_MAX + 32];
    if (build_path(os, bucket, object, path, sizeof(path), dir, sizeof(dir)) != 0)
        return CR_OS_ERR;
    if (mkdir_p(dir) != 0) return CR_OS_ERR;

    static unsigned long long tmp_seq;
    int n = snprintf(tmp, sizeof(tmp), "%s/.cr-tmp-%ld-%llu", dir,
                     (long)getpid(), tmp_seq++);
    if (n < 0 || (size_t)n >= sizeof(tmp)) return CR_OS_ERR;

    FILE *f = fopen(tmp, "wb");
    if (f == NULL) return CR_OS_ERR;
    if (len > 0 && fwrite(data, 1, len, f) != len) {
        fclose(f);
        unlink(tmp);
        return CR_OS_ERR;
    }
    if (fflush(f) != 0 || fsync(fileno(f)) != 0) {
        fclose(f);
        unlink(tmp);
        return CR_OS_ERR;
    }
    if (fclose(f) != 0) {
        unlink(tmp);
        return CR_OS_ERR;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return CR_OS_ERR;
    }
    /*  best-effort：把目录项变更落盘。 */
    int dfd = open(dir, O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) {
        (void)fsync(dfd);
        close(dfd);
    }
    return CR_OS_OK;
}

int cr_os_get(const cr_os_t *os, const char *bucket, const char *object,
              void **out, size_t *out_len) {
    char path[CR_OS_PATH_MAX + CR_OS_KEY_MAX + 16];
    if (build_path(os, bucket, object, path, sizeof(path), NULL, 0) != 0)
        return CR_OS_ERR;
    struct stat st;
    if (stat(path, &st) != 0) return errno == ENOENT ? CR_OS_NOTFOUND : CR_OS_ERR;
    if (!S_ISREG(st.st_mode)) return CR_OS_ERR;

    FILE *f = fopen(path, "rb");
    if (f == NULL) return CR_OS_ERR;
    size_t len = (size_t)st.st_size;
    unsigned char *buf = (unsigned char *)malloc(len + 1);
    if (buf == NULL) {
        fclose(f);
        return CR_OS_ERR;
    }
    size_t got = 0;
    while (got < len) {
        size_t r = fread(buf + got, 1, len - got, f);
        if (r == 0) {
            if (ferror(f)) { free(buf); fclose(f); return CR_OS_ERR; }
            break;
        }
        got += r;
    }
    fclose(f);
    buf[got] = '\0';
    if (out != NULL) *out = buf;
    else free(buf);
    if (out_len != NULL) *out_len = got;
    return CR_OS_OK;
}

int cr_os_exists(const cr_os_t *os, const char *bucket, const char *object) {
    char path[CR_OS_PATH_MAX + CR_OS_KEY_MAX + 16];
    if (build_path(os, bucket, object, path, sizeof(path), NULL, 0) != 0) return 0;
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int cr_os_remove(cr_os_t *os, const char *bucket, const char *object) {
    char path[CR_OS_PATH_MAX + CR_OS_KEY_MAX + 16];
    if (build_path(os, bucket, object, path, sizeof(path), NULL, 0) != 0) return CR_OS_ERR;
    if (unlink(path) != 0 && errno != ENOENT) return CR_OS_ERR;
    return CR_OS_OK;
}

static int rm_rf(const char *path) {
    DIR *d = opendir(path);
    if (d == NULL) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char p[CR_OS_PATH_MAX + CR_OS_KEY_MAX + 64];
        if (snprintf(p, sizeof(p), "%s/%s", path, de->d_name) >= (int)sizeof(p)) continue;
        struct stat st;
        if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            (void)rm_rf(p);
        } else {
            unlink(p);
        }
    }
    closedir(d);
    return rmdir(path);
}

int cr_os_erase_root(cr_os_t *os) {
    if (os == NULL || os->root[0] == '\0') return CR_OS_ERR;
    return rm_rf(os->root);
}
