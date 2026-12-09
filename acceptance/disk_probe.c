/*
 * acceptance/disk_probe.c —— 万次写入与盘上实测的独立探针
 *
 * 用法：disk_probe <path> <block_size> <writes> <logical_len>
 * 对文件 path 顺序写 writes 个块帧（每次逻辑长度 logical_len），
 * 用 wa_frame_write() 落盘、wa_record() 计数，结束后 fstat 报
 * st_size / st_blocks。文件保留在磁盘上，由 run_acceptance.sh 再用
 * 系统 stat / du 独立复核，随后删除。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include "writeamp.h"

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: %s <path> <block_size> <writes> <logical_len>\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    unsigned int B = (unsigned int)strtoul(argv[2], NULL, 10);
    unsigned long NW = strtoul(argv[3], NULL, 10);
    unsigned long L = strtoul(argv[4], NULL, 10);

    unsigned char *payload = malloc(L ? L : 1);
    if (!payload) { fprintf(stderr, "malloc payload failed\n"); return 2; }
    memset(payload, 0x5A, L);

    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) { perror("open"); free(payload); return 2; }

    wa_t w;
    wa_init(&w);
    wa_config(&w, B);

    int err = 0;
    for (unsigned long i = 0; i < NW; i++) {
        unsigned long got = wa_frame_write(fd, payload, L, B);
        if (got == (unsigned long)-1) { err = 1; break; }
        wa_record(&w, L, got);
    }
    if (fsync(fd) != 0) perror("fsync");
    struct stat st;
    if (fstat(fd, &st) != 0) { perror("fstat"); close(fd); free(payload); return 2; }
    close(fd);
    free(payload);

    double ratio = wa_ratio(&w);
    double disk_ratio = (double)st.st_size / (double)w.logical;
    printf("probe path=%s block_size=%u writes=%lu logical_len=%lu\n", path, B, NW, L);
    printf("counter logical=%lu phys=%lu ratio=%.6f writes=%lu\n",
           w.logical, w.phys, ratio, w.writes);
    printf("disk fstat st_size=%ld st_blocks=%ld alloc_bytes=%ld disk_ratio=%.6f\n",
           (long)st.st_size, (long)st.st_blocks, (long)st.st_blocks * 512L, disk_ratio);
    printf("match_counter_vs_stsize=%s\n",
           (unsigned long)st.st_size == w.phys ? "yes" : "no");
    printf("VERDICT: %s\n",
           (!err && (unsigned long)st.st_size == w.phys &&
            w.writes == NW && ratio > 1.0) ? "PASS" : "FAIL");
    return (!err && (unsigned long)st.st_size == w.phys && w.writes == NW) ? 0 : 1;
}
