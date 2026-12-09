#include "cr_version_table.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * 版本表物理格式（小端，逐帧追加）：
 *   文件头 8B : "CRVT" | u16 version=1 | u16 reserved=0
 *   记录帧    : u32 payload_len
 *               payload: i32 key | u32 ver | i32 val | u64 blob_len
 *                        | u16 object_len | object[object_len]
 *               u32 crc32(payload)
 * 帧很短（<= 286B），每条版本一行；CRC 覆盖整条 payload。
 */

static const unsigned char CR_VT_MAGIC[4] = { 'C', 'R', 'V', 'T' };
#define CR_VT_HDR_SIZE 8u
#define CR_VT_FIXED_PAYLOAD 22u /* 4+4+4+8+2 */
#define CR_VT_MAX_PAYLOAD (CR_VT_FIXED_PAYLOAD + CR_VT_OBJECT_MAX)

unsigned int cr_crc32(const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    unsigned int crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (unsigned int)(0 - (int)(crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

static void put_u16(unsigned char *p, uint16_t v) { p[0] = (unsigned char)(v & 0xff); p[1] = (unsigned char)((v >> 8) & 0xff); }
static void put_u32(unsigned char *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (unsigned char)((v >> (8 * i)) & 0xff);
}
static void put_u64(unsigned char *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)((v >> (8 * i)) & 0xff);
}
static uint16_t get_u16(const unsigned char *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t get_u32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t get_u64(const unsigned char *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static int write_header(FILE *f) {
    unsigned char hdr[CR_VT_HDR_SIZE];
    memcpy(hdr, CR_VT_MAGIC, 4);
    put_u16(hdr + 4, 1);
    put_u16(hdr + 6, 0);
    return fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr) ? 0 : -1;
}

int cr_vt_open(cr_vt_t *vt, const char *path) {
    if (vt == NULL || path == NULL || path[0] == '\0') return CR_VT_EINVAL;
    memset(vt, 0, sizeof(*vt));
    if (strlen(path) >= CR_VT_PATH_MAX) return CR_VT_EINVAL;
    snprintf(vt->path, sizeof(vt->path), "%s", path);

    struct stat st;
    if (stat(path, &st) != 0) {
        FILE *f = fopen(path, "wb");
        if (f == NULL) return CR_VT_IO;
        if (write_header(f) != 0 || fclose(f) != 0) return CR_VT_IO;
    } else if (st.st_size == 0) {
        FILE *f = fopen(path, "ab");
        if (f == NULL) return CR_VT_IO;
        if (write_header(f) != 0 || fclose(f) != 0) return CR_VT_IO;
    }

    FILE *f = fopen(path, "ab");
    if (f == NULL) return CR_VT_IO;
    vt->fp = f;
    vt->count = 0;
    return CR_VT_OK;
}

int cr_vt_append(cr_vt_t *vt, const cr_vt_row_t *row) {
    if (vt == NULL || vt->fp == NULL || row == NULL) return CR_VT_EINVAL;
    size_t olen = strlen(row->object);
    if (olen > CR_VT_OBJECT_MAX) return CR_VT_EINVAL;

    unsigned char payload[CR_VT_MAX_PAYLOAD];
    unsigned char *p = payload;
    put_u32(p, (uint32_t)row->key); p += 4;
    put_u32(p, row->ver);           p += 4;
    put_u32(p, (uint32_t)row->val); p += 4;
    put_u64(p, (uint64_t)row->blob_len); p += 8;
    put_u16(p, (uint16_t)olen);    p += 2;
    memcpy(p, row->object, olen);  p += olen;
    uint32_t payload_len = (uint32_t)(p - payload);

    unsigned char frame[4 + CR_VT_MAX_PAYLOAD + 4];
    unsigned char *q = frame;
    put_u32(q, payload_len); q += 4;
    memcpy(q, payload, payload_len); q += payload_len;
    put_u32(q, cr_crc32(payload, payload_len)); q += 4;
    size_t frame_len = (size_t)(q - frame);

    FILE *f = (FILE *)vt->fp;
    if (fwrite(frame, 1, frame_len, f) != frame_len) return CR_VT_IO;
    if (fflush(f) != 0 || fsync(fileno(f)) != 0) return CR_VT_IO;
    vt->count++;
    return CR_VT_OK;
}

int cr_vt_close(cr_vt_t *vt) {
    if (vt == NULL) return CR_VT_EINVAL;
    int rc = CR_VT_OK;
    if (vt->fp != NULL) {
        if (fclose((FILE *)vt->fp) != 0) rc = CR_VT_IO;
        vt->fp = NULL;
    }
    return rc;
}

int cr_vt_replay(const char *path, void *ctx,
                  int (*on_row)(void *ctx, const cr_vt_row_t *row)) {
    if (path == NULL || on_row == NULL) return CR_VT_EINVAL;
    FILE *f = fopen(path, "rb");
    if (f == NULL) return CR_VT_IO;

    unsigned char hdr[CR_VT_HDR_SIZE];
    size_t hr = fread(hdr, 1, sizeof(hdr), f);
    if (hr == 0 && feof(f)) { fclose(f); return CR_VT_OK; } /* 空表 */
    if (hr != sizeof(hdr) || memcmp(hdr, CR_VT_MAGIC, 4) != 0) { fclose(f); return CR_VT_CORRUPT; }

    int rc = CR_VT_OK;
    for (;;) {
        unsigned char lenbuf[4];
        size_t lr = fread(lenbuf, 1, sizeof(lenbuf), f);
        if (lr == 0 && feof(f)) break; /* 正常到尾 */
        if (lr != sizeof(lenbuf)) { rc = CR_VT_CORRUPT; break; } /* 半帧 */
        uint32_t plen = get_u32(lenbuf);
        if (plen < CR_VT_FIXED_PAYLOAD || plen > CR_VT_MAX_PAYLOAD) { rc = CR_VT_CORRUPT; break; }

        unsigned char *payload = (unsigned char *)malloc(plen);
        unsigned char crcbuf[4];
        if (payload == NULL) { rc = CR_VT_IO; break; }
        size_t pr = fread(payload, 1, plen, f);
        size_t cr = fread(crcbuf, 1, sizeof(crcbuf), f);
        if (pr != plen || cr != sizeof(crcbuf)) { free(payload); rc = CR_VT_CORRUPT; break; }
        if (get_u32(crcbuf) != cr_crc32(payload, plen)) { free(payload); rc = CR_VT_CORRUPT; break; }

        const unsigned char *p = payload;
        cr_vt_row_t row;
        memset(&row, 0, sizeof(row));
        row.key = (int32_t)get_u32(p); p += 4;
        row.ver = get_u32(p);          p += 4;
        row.val = (int32_t)get_u32(p); p += 4;
        row.blob_len = (unsigned long long)get_u64(p); p += 8;
        uint16_t olen = get_u16(p);    p += 2;
        if ((uint32_t)olen != plen - CR_VT_FIXED_PAYLOAD || olen > CR_VT_OBJECT_MAX) {
            free(payload); rc = CR_VT_CORRUPT; break;
        }
        memcpy(row.object, p, olen);
        row.object[olen] = '\0';
        free(payload);

        int cb = on_row(ctx, &row);
        if (cb != 0) { rc = cb; break; }
    }
    fclose(f);
    return rc;
}
