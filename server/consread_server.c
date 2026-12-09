/*
 * consread 一致性读服务端（极简 HTTP/1.1，仅 POSIX socket，无第三方依赖）。
 *
 * 读路径直接使用 cr_repo 的内存一致性读索引（cr_get）：
 *   GET  /api/health
 *   GET  /api/keys/<key>/versions/<ver>        按版本读；不存在 -> 404
 *   PUT  /api/keys/<key>/versions/<ver>        写入（body 为整数或 {"val":n}）
 *   GET  /api/keys/<key>/versions               版本历史（按版本升序）
 *   GET  / /app.js /style.css                  前端“按接口按版本看”的页面
 *
 * 持久化由 cr_repo 组装：版本文件进对象存储，版本记录进数据库版本表。
 * 单线程迭代处理连接，足够验收/演示；生产形态可在 cr_repo 外加读写锁与线程池。
 */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "cr_repo.h"

#define CR_HTTP_RAW_CAP (64 * 1024)
#define CR_BODY_CAP     8192
#define CR_LIST_CAP     1024

typedef struct {
    char method[16];
    char path[512];
    char content_type[128];
    char body[CR_BODY_CAP + 1];
    size_t body_len;
} http_req_t;

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int sig) { (void)sig; g_stop = 1; }

static int strict_int(const char *s, int *out) {
    if (s == NULL || *s == '\0') return -1;
    char *end = NULL;
    long x = strtol(s, &end, 10);
    while (end && *end == ' ') end++;
    if (end == s || (end && *end != '\0')) return -1;
    if (x < -2147483647L - 1 || x > 2147483647L) return -1;
    *out = (int)x;
    return 0;
}

static int strict_uint(const char *s, unsigned *out) {
    if (s == NULL || *s == '\0') return -1;
    char *end = NULL;
    unsigned long x = strtoul(s, &end, 10);
    while (end && *end == ' ') end++;
    if (end == s || (end && *end != '\0')) return -1;
    *out = (unsigned)x;
    return 0;
}

static int read_http_request(int fd, http_req_t *req, char *raw, size_t rawcap) {
    size_t total = 0;
    long header_len = -1;
    char *hend = NULL;
    for (;;) {
        if (total >= rawcap - 1) return -1;
        ssize_t n = recv(fd, raw + total, rawcap - 1 - total, 0);
        if (n <= 0) return -1;
        total += (size_t)n;
        raw[total] = '\0';
        char *h = strstr(raw, "\r\n\r\n");
        if (h != NULL) {
            hend = h + 4;
            header_len = (long)(h - raw);
            break;
        }
    }
    /* 请求行 */
    char *line_end = strstr(raw, "\r\n");
    if (line_end == NULL) return -1;
    *line_end = '\0';
    if (sscanf(raw, "%15s %511s", req->method, req->path) != 2) return -1;
    *line_end = '\r';

    /* 头部：找 Content-Length 与 Content-Type（大小写不敏感的简单匹配）。 */
    char *h = line_end + 2;
    req->content_type[0] = '\0';
    long content_length = 0;
    while (h < hend - 2) {
        char *eol = strstr(h, "\r\n");
        if (eol == NULL) break;
        *eol = '\0';
        if (!strncasecmp(h, "content-length:", 15))
            content_length = strtol(h + 15, NULL, 10);
        if (!strncasecmp(h, "content-type:", 13)) {
            const char *v = h + 13;
            while (*v == ' ' || *v == '\t') v++;
            snprintf(req->content_type, sizeof(req->content_type), "%s", v);
        }
        *eol = '\r';
        h = eol + 2;
    }
    if (content_length < 0 || content_length > CR_BODY_CAP) content_length = 0;

    size_t have_body = total - (size_t)(hend - raw);
    while (have_body < (size_t)content_length) {
        if (total >= rawcap - 1) return -1;
        ssize_t n = recv(fd, raw + total, rawcap - 1 - total, 0);
        if (n <= 0) return -1;
        total += (size_t)n;
        raw[total] = '\0';
        have_body = total - (size_t)(hend - raw);
    }
    req->body_len = (size_t)content_length;
    if (req->body_len > CR_BODY_CAP) req->body_len = CR_BODY_CAP;
    memcpy(req->body, hend, req->body_len);
    req->body[req->body_len] = '\0';
    (void)header_len;
    return 0;
}

static void send_response(int fd, int status, const char *ctype,
                         const char *body, size_t len) {
    const char *reason = "OK";
    switch (status) {
        case 200: reason = "OK"; break;
        case 204: reason = "No Content"; break;
        case 400: reason = "Bad Request"; break;
        case 404: reason = "Not Found"; break;
        case 405: reason = "Method Not Allowed"; break;
        case 500: reason = "Internal Server Error"; break;
        default: reason = "OK"; break;
    }
    char hdr[640];
    int hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n"
                      "Access-Control-Allow-Origin: *\r\n"
                      "Access-Control-Allow-Methods: GET, PUT, POST, OPTIONS\r\n"
                      "Access-Control-Allow-Headers: Content-Type\r\n"
                      "\r\n",
                      status, reason, ctype, len);
    if (hn > 0) (void)send(fd, hdr, (size_t)hn, 0);
    if (body != NULL && len > 0) (void)send(fd, body, len, 0);
}

static void send_json(int fd, int status, const char *json) {
    send_response(fd, status, "application/json; charset=utf-8", json, strlen(json));
}

/* 从 JSON 体里取 "val"/"value" 整数；非 JSON 体按裸十进制整数解析。 */
static int parse_value_body(const http_req_t *req, int *val) {
    int is_json = strstr(req->content_type, "application/json") != NULL ||
                  strchr(req->body, '{') != NULL;
    const char *num = req->body;
    if (is_json) {
        const char *key = strstr(req->body, "\"val\"");
        if (key == NULL) key = strstr(req->body, "\"value\"");
        if (key == NULL) return -1;
        const char *colon = strchr(key, ':');
        if (colon == NULL) return -1;
        num = colon + 1;
        while (*num == ' ' || *num == '\t') num++;
    }
    char *end = NULL;
    long x = strtol(num, &end, 10);
    if (end == num || x < -2147483647L - 1 || x > 2147483647L) return -1;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (is_json) {
        if (*end != ',' && *end != '}' && *end != ']' && *end != '\0') return -1;
    } else if (*end != '\0') {
        return -1;
    }
    *val = (int)x;
    return 0;
}

static char *load_static(const char *web_dir, const char *url_path,
                         const char **ctype_out, size_t *len_out) {
    const char *name = NULL;
    const char *ctype = "application/octet-stream";
    if (strcmp(url_path, "/") == 0 || strcmp(url_path, "/index.html") == 0) {
        name = "index.html"; ctype = "text/html; charset=utf-8";
    } else if (strcmp(url_path, "/app.js") == 0) {
        name = "app.js"; ctype = "application/javascript; charset=utf-8";
    } else if (strcmp(url_path, "/style.css") == 0) {
        name = "style.css"; ctype = "text/css; charset=utf-8";
    }
    if (name == NULL) return NULL;
    char path[600];
    if (snprintf(path, sizeof(path), "%s/%s", web_dir, name) >= (int)sizeof(path))
        return NULL;
    FILE *f = fopen(path, "rb");
    if (f == NULL) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (buf == NULL) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';
    *len_out = rd;
    *ctype_out = ctype;
    return buf;
}

static void handle_conn(int fd, cr_repo_t *repo, const char *web_dir) {
    char *raw = (char *)malloc(CR_HTTP_RAW_CAP);
    if (raw == NULL) return;
    http_req_t req;
    memset(&req, 0, sizeof(req));
    if (read_http_request(fd, &req, raw, CR_HTTP_RAW_CAP) != 0) {
        free(raw);
        return;
    }
    free(raw);

    char *q = strchr(req.path, '?');
    if (q != NULL) *q = '\0';

    if (strcmp(req.method, "OPTIONS") == 0) {
        send_response(fd, 204, "text/plain", NULL, 0);
        return;
    }

    if (strcmp(req.path, "/api/health") == 0 && strcmp(req.method, "GET") == 0) {
        send_json(fd, 200, "{\"ok\":true,\"service\":\"consread\",\"mode\":\"versioned-read\"}");
        return;
    }

    /* /api/keys/<key>/versions[/<ver>] */
    if (strncmp(req.path, "/api/keys/", 10) == 0) {
        char *p = req.path + 10;
        char *slash = strchr(p, '/');
        if (slash == NULL) { send_json(fd, 404, "{\"error\":\"not_found\"}"); return; }
        *slash = '\0';
        int key = 0;
        if (strict_int(p, &key) != 0) {
            send_json(fd, 400, "{\"error\":\"bad_key\"}");
            return;
        }
        char *rest = slash + 1;

        if (strcmp(rest, "versions") == 0) {
            if (strcmp(req.method, "GET") != 0) {
                send_json(fd, 405, "{\"error\":\"method_not_allowed\"}");
                return;
            }
            unsigned vers[CR_LIST_CAP];
            int vals[CR_LIST_CAP];
            int total = cr_repo_list(repo, key, vers, vals, CR_LIST_CAP);
            if (total < 0) { send_json(fd, 500, "{\"error\":\"list_failed\"}"); return; }
            char json[65536];
            int off = snprintf(json, sizeof(json),
                               "{\"key\":%d,\"total\":%d,\"truncated\":%s,\"versions\":[",
                               key, total, total > CR_LIST_CAP ? "true" : "false");
            int take = total < CR_LIST_CAP ? total : CR_LIST_CAP;
            for (int i = 0; i < take && off < (int)sizeof(json) - 64; i++) {
                off += snprintf(json + off, sizeof(json) - (size_t)off,
                                "%s{\"ver\":%u,\"val\":%d}", i ? "," : "", vers[i], vals[i]);
            }
            off += snprintf(json + off, sizeof(json) - (size_t)off, "]}");
            send_json(fd, 200, json);
            return;
        }

        if (strncmp(rest, "versions/", 9) == 0) {
            char *vs = rest + 9;
            if (*vs == '\0' || strchr(vs, '/') != NULL) {
                send_json(fd, 404, "{\"error\":\"not_found\"}");
                return;
            }
            unsigned ver = 0;
            if (strict_uint(vs, &ver) != 0) {
                send_json(fd, 400, "{\"error\":\"bad_version\"}");
                return;
            }

            if (strcmp(req.method, "GET") == 0) {
                int val = 0;
                int hit = cr_repo_get_int(repo, key, ver, &val);
                if (hit == 1) {
                    char json[160];
                    snprintf(json, sizeof(json),
                             "{\"key\":%d,\"ver\":%u,\"val\":%d}", key, ver, val);
                    send_json(fd, 200, json);
                } else if (hit == 0) {
                    char json[200];
                    snprintf(json, sizeof(json),
                             "{\"error\":\"version_not_found\",\"key\":%d,\"ver\":%u}",
                             key, ver);
                    send_json(fd, 404, json);
                } else {
                    send_json(fd, 500, "{\"error\":\"read_failed\"}");
                }
                return;
            }

            if (strcmp(req.method, "PUT") == 0 || strcmp(req.method, "POST") == 0) {
                int val = 0;
                if (parse_value_body(&req, &val) != 0) {
                    send_json(fd, 400, "{\"error\":\"bad_value\",\"hint\":\"body is integer or {\\\"val\\\":n}\"}");
                    return;
                }
                int rc = cr_repo_put_int(repo, key, ver, val);
                if (rc != 0) {
                    char json[200];
                    snprintf(json, sizeof(json), "{\"error\":\"write_failed\",\"rc\":%d}", rc);
                    send_json(fd, 500, json);
                    return;
                }
                char json[160];
                snprintf(json, sizeof(json),
                         "{\"ok\":true,\"key\":%d,\"ver\":%u,\"val\":%d}", key, ver, val);
                send_json(fd, 200, json);
                return;
            }

            send_json(fd, 405, "{\"error\":\"method_not_allowed\"}");
            return;
        }

        send_json(fd, 404, "{\"error\":\"not_found\"}");
        return;
    }

    /* 静态前端 */
    size_t flen = 0;
    const char *ctype = NULL;
    char *file = load_static(web_dir, req.path, &ctype, &flen);
    if (file != NULL) {
        send_response(fd, 200, ctype, file, flen);
        free(file);
        return;
    }
    send_json(fd, 404, "{\"error\":\"not_found\"}");
}

int main(int argc, char **argv) {
    const char *port_s = "18901";
    const char *data_dir = "var/consread";
    const char *web_dir = "web";

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *val = NULL;
        if (!strncmp(a, "--port=", 7)) val = a + 7;
        else if (!strcmp(a, "--port") && i + 1 < argc) val = argv[++i];
        else if (!strncmp(a, "--data-dir=", 11)) val = a + 11;
        else if (!strcmp(a, "--data-dir") && i + 1 < argc) val = argv[++i];
        else if (!strncmp(a, "--web-dir=", 10)) val = a + 10;
        else if (!strcmp(a, "--web-dir") && i + 1 < argc) val = argv[++i];
        else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            printf("usage: %s [--port N] [--data-dir D] [--web-dir W]\n", argv[0]);
            return 0;
        }
        if (val != NULL) {
            if (!strncmp(a, "--port", 6)) port_s = val;
            else if (!strncmp(a, "--data-dir", 10)) data_dir = val;
            else if (!strncmp(a, "--web-dir", 9)) web_dir = val;
        }
    }
    int port = atoi(port_s);
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "invalid port: %s\n", port_s);
        return 2;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    cr_repo_t repo;
    int rc = cr_repo_open(&repo, data_dir);
    if (rc != 0) {
        fprintf(stderr, "cr_repo_open(%s) failed rc=%d\n", data_dir, rc);
        return 1;
    }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); cr_repo_close(&repo); return 1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close(lfd);
        cr_repo_close(&repo);
        return 1;
    }
    if (listen(lfd, 16) != 0) {
        perror("listen");
        close(lfd);
        cr_repo_close(&repo);
        return 1;
    }
    printf("consread-server listening http://127.0.0.1:%d data=%s web=%s\n",
           port, data_dir, web_dir);
    fflush(stdout);

    while (!g_stop) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int cfd = accept(lfd, (struct sockaddr *)&caddr, &clen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }
        handle_conn(cfd, &repo, web_dir);
        close(cfd);
    }

    close(lfd);
    cr_repo_close(&repo);
    printf("consread-server stopped\n");
    return 0;
}
