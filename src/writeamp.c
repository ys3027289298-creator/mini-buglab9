/*
 * writeamp.c —— 写放大统计与块帧落盘模型
 *
 * 修复要点（对应题目里的三处失真）：
 *   1. 物理量不再照抄逻辑量。一次写入按块几何切成块帧，
 *      实际落盘字节由 wa_physical_for() 计算，并由 wa_frame_write()
 *      真正写出同样的字节到文件，计数与盘上实测同源。
 *   2. 放大比是 phys / logical 两个计数的比值（wa_ratio），
 *      不再用整数直接相除的旧 wa_amp 口径当报表值。
 *   3. 所有除法先判 logical == 0，零流量返回 0.0，不触发除零。
 */
#include "writeamp.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* CRC32（IEEE 多项式，与 zlib.crc32 同口径），写进提交记录做帧校验。  */
/* ------------------------------------------------------------------ */
static uint32_t wa_crc_table[256];
static int wa_crc_table_ready = 0;

static void wa_crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        wa_crc_table[i] = c;
    }
    wa_crc_table_ready = 1;
}

static uint32_t wa_crc32(const void *data, size_t len) {
    if (!wa_crc_table_ready) wa_crc_init();
    const unsigned char *p = (const unsigned char *)data;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++)
        c = wa_crc_table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ */
/* 计数器                                                              */
/* ------------------------------------------------------------------ */
void wa_init(wa_t *w) {
    if (!w) return;
    w->logical = 0;
    w->phys = 0;
    w->writes = 0;
    w->batches = 0;
    w->block_size = WA_BLOCK_DEFAULT;
}

int wa_config(wa_t *w, unsigned int block_size) {
    /* 任意正块长都接受（模型对 B>=1 成立）；题面扫描区间是 512..1MiB。
     * 0 是非法几何，拒绝且保持原值，避免任何下游取模/除法拿到 0。 */
    if (!w || block_size == 0) return 0;
    w->block_size = block_size;
    return 1;
}

unsigned long wa_physical_for(unsigned long logical, unsigned int block_size) {
    if (logical == 0) return 0;
    unsigned long B = block_size ? (unsigned long)block_size : WA_BLOCK_DEFAULT;
    /* nb = ceil(logical / B)，用整除+余数避免 logical+B-1 溢出。 */
    unsigned long nb = logical / B + (logical % B != 0);
    return nb * (B + (unsigned long)WA_COMMIT_BYTES);
}

void wa_record(wa_t *w, unsigned long logical_bytes, unsigned long physical_bytes) {
    if (!w) return;
    w->logical += logical_bytes;
    w->phys += physical_bytes;
    w->writes += 1;
}

void wa_record_batch(wa_t *w, unsigned long logical_bytes,
                     unsigned long physical_bytes, unsigned long n_writes) {
    if (!w) return;
    w->logical += logical_bytes;
    w->phys += physical_bytes;
    w->writes += n_writes;
    w->batches += 1;
}

double wa_ratio_of(unsigned long logical, unsigned long physical) {
    if (logical == 0) return 0.0;
    return (double)physical / (double)logical;
}

double wa_ratio(const wa_t *w) {
    if (!w) return 0.0;
    return wa_ratio_of(w->logical, w->phys);
}

void wa_add(wa_t *w, unsigned long logic) {
    if (!w) return;
    if (w->block_size == 0) w->block_size = WA_BLOCK_DEFAULT;
    /* 旧入口的物理量按真实块帧模型记，不再 w->phys += logic。 */
    wa_record(w, logic, wa_physical_for(logic, w->block_size));
}

unsigned long wa_amp(const wa_t *w) {
    if (!w || w->logical == 0) return 0;
    return w->phys / w->logical;
}

/* ------------------------------------------------------------------ */
/* 块帧落盘：与服务端 FFI、验收测试共用的唯一帧格式。                    */
/* ------------------------------------------------------------------ */
static void put_le32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static void put_le64(unsigned char *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)((v >> (8 * i)) & 0xFF);
}

static int write_all(int fd, const unsigned char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) { errno = EIO; return -1; }
        off += (size_t)n;
    }
    return 0;
}

unsigned long wa_frame_write(int fd, const void *payload,
                             unsigned long len, unsigned int block_size) {
    if (fd < 0) return (unsigned long)-1;
    if (len == 0) return 0;
    if (payload == NULL) { errno = EINVAL; return (unsigned long)-1; }
    unsigned long B = block_size ? (unsigned long)block_size : WA_BLOCK_DEFAULT;
    unsigned long nb = len / B + (len % B != 0);
    size_t frame_bytes = (size_t)(B + (unsigned long)WA_COMMIT_BYTES);
    unsigned char *frame = (unsigned char *)malloc(frame_bytes);
    if (!frame) return (unsigned long)-1;

    const unsigned char *data = (const unsigned char *)payload;
    unsigned long total_written = 0;

    for (unsigned long bi = 0; bi < nb; bi++) {
        unsigned long chunk = len - bi * B;
        if (chunk > B) chunk = B;

        /* 前 B 字节是数据区：本块真实载荷 + 零填充到整块。 */
        memset(frame, 0, B);
        memcpy(frame, data + bi * B, (size_t)chunk);
        uint32_t crc = wa_crc32(frame, (size_t)B);

        /* 后 WA_COMMIT_BYTES 字节是提交记录，先清零再填头部。 */
        unsigned char *commit = frame + B;
        memset(commit, 0, WA_COMMIT_BYTES);
        commit[0] = (unsigned char)WA_FRAME_MAGIC0;
        commit[1] = (unsigned char)WA_FRAME_MAGIC1;
        commit[2] = (unsigned char)WA_FRAME_MAGIC2;
        commit[3] = (unsigned char)WA_FRAME_VERSION;
        put_le32(commit + 4, (uint32_t)B);
        put_le32(commit + 8, (uint32_t)bi);
        put_le64(commit + 12, (uint64_t)chunk);
        put_le32(commit + 20, crc);
        put_le32(commit + 24, (uint32_t)WA_COMMIT_BYTES);

        if (write_all(fd, frame, frame_bytes) != 0) {
            free(frame);
            return (unsigned long)-1;
        }
        total_written += (unsigned long)frame_bytes;
    }

    free(frame);
    /* 自检：实际写出量必须等于模型口径，否则说明格式与模型漂移。 */
    if (total_written != wa_physical_for(len, (unsigned int)B))
        return (unsigned long)-1;
    return total_written;
}
