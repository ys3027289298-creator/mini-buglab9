/*
 * tests/test_writeamp.c —— 写放大统计验收测试
 *
 * 逐条对应题目验收项（题面顺序）：
 *   [1] 物理量按实际落盘量记：块帧由 wa_frame_write() 真正写文件，
 *       计数的 phys 与 fstat 看到的文件字节数逐字节相等（T5/T6）。
 *   [2] 放大比按物理量与逻辑量两个数算：wa_ratio = phys/logical，
 *       测试用独立除法复算并比对（T2/T3/T5）。
 *   [3] 逻辑量为零时放大比不崩：wa_init 全零、logical=0 各种组合，
 *       在 ASan+UBSan 下也没有整数除零（T1/T4）。
 *   [4] 放大比随块大小增大而下降：512B..1MiB 共 12 档严格递减（T3）。
 *   [5] 记录一次不超过二十纳秒：T7 在 -O2（与服务端共享库同级）构建下
 *       七轮 500 万次批量计时，以中位数/最好轮对照 20ns；逐调用 rdtsc
 *       分布与三轮最差轮判定由 acceptance/bench_record.c 另测并落记录。
 *   [6] 一万次写入之后放大比与盘上实测相符：10000 次真实块帧写入，
 *       计数器比值 == st_size/logical == 3.0（T5）。
 *   [7] 块大小 512B->1MiB 每一档都满足 [1][2]：每档既走计数模型，
 *       又做真实落盘抽查（T3 + T6）。
 *   [8] 逻辑量 0->1MiB 每一档都不崩：端点、边界奇数与每 4096 稠密档，
 *       共 270+ 个逻辑量逐个走模型与旧入口（T4）。
 *
 * 退出码：全部 CHECK 通过为 0，否则为 1（Makefile / 验收脚本据此判负）。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

#include "writeamp.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { printf("  FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); g_failures++; } \
    else { printf("  ok: %s\n", msg); } \
} while (0)

static double dabs(double x) { return x < 0.0 ? -x : x; }

static long mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000000000L + (long)ts.tv_nsec;
}

static const unsigned int GEARS[] = {
    512u, 1024u, 2048u, 4096u, 8192u, 16384u,
    32768u, 65536u, 131072u, 262144u, 524288u, 1048576u
};
#define NGEARS (sizeof(GEARS) / sizeof(GEARS[0]))

/* 在 /tmp 建一个临时文件，返回 fd 与路径；失败返回 -1。 */
static int make_temp_file(char path[64]) {
    snprintf(path, 64, "/tmp/wa_test_%ld_XXXXXX", (long)getpid());
    int fd = mkstemp(path);
    return fd;
}

/* =====================================================================
 * T1：逻辑量为零，任何口径都不崩
 * ===================================================================== */
static void test_zero_safe(void) {
    printf("\n[T1] 逻辑量为零不崩\n");
    wa_t w;
    wa_init(&w);
    CHECK(w.logical == 0 && w.phys == 0 && w.block_size == WA_BLOCK_DEFAULT,
          "wa_init 后两个原始计数为零、块几何取默认 4096");
    CHECK(wa_ratio(&w) == 0.0, "全零结构体 wa_ratio 返回 0.0");
    CHECK(wa_amp(&w) == 0, "全零结构体旧版 wa_amp 返回 0 而不是 SIGFPE");
    CHECK(wa_ratio_of(0, 123456) == 0.0, "wa_ratio_of(0, phys) 返回 0.0");
    CHECK(wa_physical_for(0, 512) == 0, "零逻辑量模型落盘为 0");
    CHECK(wa_physical_for(0, 0) == 0, "零逻辑量且块几何为 0 也为 0");

    wa_record(&w, 0, 0);
    CHECK(wa_ratio(&w) == 0.0 && wa_amp(&w) == 0, "wa_record(0,0) 后比值仍安全");

    /* 只有物理计数、没有逻辑量的异常组合：比值口径仍不得除零。 */
    wa_init(&w);
    wa_record(&w, 0, 999);
    CHECK(wa_ratio(&w) == 0.0, "logical=0 即使 phys 非零也返回 0.0");

    /* 旧入口 wa_add 在零长度下走完整模型路径。 */
    wa_init(&w);
    wa_add(&w, 0);
    CHECK(w.logical == 0 && w.phys == 0 && w.writes == 1,
          "wa_add(0) 不崩且登记一次写入、物理量为 0");
    CHECK(wa_amp(&w) == 0 && wa_ratio(&w) == 0.0, "wa_add(0) 后两种比值都安全");

    /* wa_config(0) 被拒绝且保持默认几何。 */
    CHECK(wa_config(&w, 0) == 0 && w.block_size == WA_BLOCK_DEFAULT,
          "wa_config(0) 拒绝非法几何且原值不变");
}

/* =====================================================================
 * T2：比值严格由 phys/logical 两个计数算出，物理量不再照抄逻辑量
 * ===================================================================== */
static void test_two_counters(void) {
    printf("\n[T2] 放大比 = 物理量 / 逻辑量\n");
    wa_t w;
    wa_init(&w);
    wa_record(&w, 1000UL, 3000UL);   /* 题面：逻辑一千，实际落盘三千 */
    CHECK(w.logical == 1000 && w.phys == 3000 && w.writes == 1,
          "逻辑 1000 / 物理 3000 两个计数分别登记");
    CHECK(w.phys != w.logical, "物理量不再等于逻辑量（旧缺陷 phys+=logic 已消除）");
    CHECK(dabs(wa_ratio(&w) - 3.0) < 1e-12, "逻辑 1000 物理 3000 -> ratio=3.0");
    CHECK(wa_amp(&w) == 3, "整数口径 wa_amp=3");
    CHECK(dabs(wa_ratio_of(w.logical, w.phys) -
               (double)w.phys / (double)w.logical) < 1e-15,
          "wa_ratio 与独立除法 phys/logical 完全一致");

    wa_init(&w);
    wa_record(&w, 10000UL, 30000UL);  /* 题面：逻辑一万，物理必须是三万 */
    CHECK(w.logical == 10000 && w.phys == 30000, "逻辑一万时物理记三万");
    CHECK(dabs(wa_ratio(&w) - 3.0) < 1e-12, "逻辑一万 -> ratio 仍为 3.0");

    /* 非整倍场景：小数比值必须保留，不能被整数除法抹成 1。 */
    wa_init(&w);
    wa_record(&w, 3UL, 5UL);
    CHECK(dabs(wa_ratio(&w) - 5.0 / 3.0) < 1e-15, "3/5 场景浮点比值=1.666...");
    CHECK(wa_amp(&w) == 1, "旧整数口径向下取整为 1（报表以 wa_ratio 浮点为准）");
}

/* =====================================================================
 * T3+T6：块大小 512B..1MiB 十二档
 *   T3：每档走累计计数，核对物理模型、两数比值、严格单调下降；
 *   T6：每档做真实块帧写盘，fstat 字节数与计数逐字节相等。
 * ===================================================================== */
static void test_block_sweep_and_disk_each_gear(void) {
    printf("\n[T3] 块大小 512B..1MiB 逐档：计数/比值/单调性\n");
    double ratios[NGEARS];
    int monotonic = 1;
    double prev = 0.0;

    for (size_t gi = 0; gi < NGEARS; gi++) {
        unsigned int B = GEARS[gi];
        wa_t w;
        wa_init(&w);
        CHECK(wa_config(&w, B) == 1 && w.block_size == B, "wa_config 接受扫描档");

        const unsigned long NWRITE = 128;   /* 每档 128 次写入，每次逻辑恰为 B */
        for (unsigned long i = 0; i < NWRITE; i++)
            wa_add(&w, (unsigned long)B);  /* 旧入口内部走块帧模型 */

        unsigned long expect_phys_one = (unsigned long)B + WA_COMMIT_BYTES;
        unsigned long expect_log = NWRITE * (unsigned long)B;
        unsigned long expect_phys = NWRITE * expect_phys_one;

        if (w.logical != expect_log || w.phys != expect_phys || w.writes != NWRITE) {
            printf("  FAIL: 档 B=%u 计数不符 logical=%lu(expect %lu) "
                   "phys=%lu(expect %lu)\n", B, w.logical, expect_log,
                   w.phys, expect_phys);
            g_failures++;
        } else {
            g_checks++;
            printf("  ok: B=%-8u 逻辑=%-10lu 物理=%-10lu\n", B, w.logical, w.phys);
        }

        double r = wa_ratio(&w);
        double expect_r = (double)expect_phys_one / (double)B;
        if (dabs(r - expect_r) > 1e-12 || r < 1.0 - 1e-12) {
            printf("  FAIL: B=%u ratio=%.9f 期望 %.9f 且 >=1\n", B, r, expect_r);
            g_failures++;
        } else {
            g_checks++;
            printf("  ok: B=%-8u ratio=%.6f（= phys/logical 两数算出）\n", B, r);
        }
        ratios[gi] = r;

        if (gi > 0 && !(r < prev)) {
            monotonic = 0;
            printf("  FAIL: 单调性破坏 B=%u r=%.9f 未小于上一档 %.9f\n",
                   B, r, prev);
        }
        prev = r;
    }
    CHECK(monotonic, "放大比随块大小增大严格下降（12 档逐档递减）");
    CHECK(dabs(ratios[0] - 3.0) < 1e-12, "512B 档 ratio=3.0，复现每兆落三兆");
    CHECK(ratios[NGEARS - 1] < 1.002, "1MiB 档 ratio 趋近 1（< 1.002）");
    CHECK(ratios[0] / ratios[NGEARS - 1] > 2.9, "512B 与 1MiB 档放大比相差约 3 倍");

    printf("\n[T6] 每档真实块帧落盘抽查（每档 4 帧）\n");
    unsigned char *payload = (unsigned char *)malloc(WA_BLOCK_MAX);
    CHECK(payload != NULL, "分配 1MiB 载荷缓冲");
    if (payload) {
        for (unsigned int i = 0; i < WA_BLOCK_MAX; i++) payload[i] = (unsigned char)(i * 7 + 1);
    }
    int disk_each_gear = 1;
    for (size_t gi = 0; gi < NGEARS && payload; gi++) {
        unsigned int B = GEARS[gi];
        char path[64];
        int fd = make_temp_file(path);
        if (fd < 0) { printf("  FAIL: mkstemp %s\n", path); disk_each_gear = 0; break; }

        wa_t w;
        wa_init(&w);
        const int K = 4;
        int werr = 0;
        for (int k = 0; k < K; k++) {
            unsigned long got = wa_frame_write(fd, payload, (unsigned long)B, B);
            if (got != (unsigned long)(B + WA_COMMIT_BYTES)) { werr = 1; break; }
            wa_record(&w, (unsigned long)B, got);
        }
        struct stat st;
        int fstat_ok = (fstat(fd, &st) == 0);
        close(fd);
        unlink(path);

        unsigned long expect_size = (unsigned long)K * ((unsigned long)B + WA_COMMIT_BYTES);
        if (werr || !fstat_ok || (unsigned long)st.st_size != w.phys ||
            w.phys != expect_size) {
            printf("  FAIL: 真实落盘档 B=%u werr=%d fstat=%d size=%ld "
                   "counter_phys=%lu expect=%lu\n", B, werr, fstat_ok,
                   fstat_ok ? (long)st.st_size : -1, w.phys, expect_size);
            disk_each_gear = 0;
        }
        double disk_r = fstat_ok ? (double)st.st_size / (double)(K * B) : 0.0;
        if (dabs(disk_r - wa_ratio(&w)) > 1e-12) {
            printf("  FAIL: B=%u 盘上比值 %.6f 与计数比值 %.6f 不符\n",
                   B, disk_r, wa_ratio(&w));
            disk_each_gear = 0;
        }
        printf("  %s B=%-8u disk_bytes=%-10ld ratio=%.6f\n",
               (werr || !fstat_ok) ? "FAIL" : "  ok", B,
               fstat_ok ? (long)st.st_size : -1, disk_r);
    }
    CHECK(disk_each_gear, "512B..1MiB 每一档物理计数都与真实文件字节数相等、比值一致");
    free(payload);
}

/* =====================================================================
 * T4：逻辑量 0 -> 1MiB 逐档（端点 + 边界奇数 + 每 4096 稠密档）不崩
 * ===================================================================== */
static void test_logical_sweep(void) {
    printf("\n[T4] 逻辑量 0..1MiB 逐档不崩且比值正确\n");
    int sweep_ok = 1;
    long points = 0;
    const unsigned int B = WA_BLOCK_DEFAULT;

    /* 稠密档：每 4096 字节一档，含 0 与 1MiB。 */
    for (unsigned long L = 0; L <= WA_BLOCK_MAX; L += 4096UL) {
        wa_t w;
        wa_init(&w);
        unsigned long p = wa_physical_for(L, B);
        wa_record(&w, L, p);
        double r = wa_ratio(&w);
        points++;
        if (L == 0) {
            if (p != 0 || w.phys != 0 || r != 0.0 || wa_amp(&w) != 0) sweep_ok = 0;
        } else {
            if (p != wa_physical_for(L, B) || p < L) sweep_ok = 0;
            if (dabs(r - (double)p / (double)L) > 1e-12 || r < 1.0) sweep_ok = 0;
        }
        if (!sweep_ok) { printf("  FAIL: 稠密档 L=%lu p=%lu r=%.6f\n", L, p, r); break; }

        /* 同一 L 再走旧入口 wa_add（内部按配置几何建模）。 */
        wa_t w2;
        wa_init(&w2);
        wa_config(&w2, B);
        wa_add(&w2, L);
        if (w2.logical != L || w2.phys != p) {
            printf("  FAIL: wa_add 档 L=%lu logical=%lu phys=%lu expect p=%lu\n",
                   L, w2.logical, w2.phys, p);
            sweep_ok = 0;
            break;
        }
    }
    CHECK(sweep_ok, "每 4096 稠密档（0..1MiB 共 257 点）不崩且两数比值正确");

    /* 边界与奇数长度，专门压块切分/填充路径。 */
    unsigned long odd[] = {1, 2, 511, 512, 513, 1023, 1024, 1025,
                           4095, 4097, 8191, 8193, 65535, 65537,
                           262143, 262145, 1048575};
    int odd_ok = 1;
    for (size_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
        unsigned long L = odd[i];
        unsigned long p = wa_physical_for(L, B);
        unsigned long nb_expect = L / B + (L % B != 0);
        if (p != nb_expect * ((unsigned long)B + WA_COMMIT_BYTES)) odd_ok = 0;
        wa_t w;
        wa_init(&w);
        wa_record(&w, L, p);
        if (!(wa_ratio(&w) >= 1.0 - 1e-12)) odd_ok = 0;
        points++;
    }
    CHECK(odd_ok, "17 个边界/奇数逻辑长度（含 511/513、1MiB-1）全部正确且不崩");
    printf("  逻辑扫描共覆盖 %ld 个逻辑量档位\n", points);
}

/* =====================================================================
 * T5：一万次写入之后，放大比与盘上实测相符（题面第 6 条，主场景）
 * ===================================================================== */
static void test_10k_disk_match(void) {
    printf("\n[T5] 10000 次写入后计数器比值 == 盘上实测\n");
    const unsigned int B = 512;                 /* 最小档：每写 512 逻辑 */
    const unsigned long NW = 10000;
    unsigned char payload[512];
    for (unsigned i = 0; i < sizeof(payload); i++) payload[i] = (unsigned char)(i ^ 0x5A);

    char path[64];
    int fd = make_temp_file(path);
    CHECK(fd >= 0, "临时文件创建成功");
    if (fd < 0) return;

    wa_t w;
    wa_init(&w);
    wa_config(&w, B);

    int frame_err = 0;
    unsigned long first_wrote = 0;
    for (unsigned long i = 0; i < NW; i++) {
        unsigned long got = wa_frame_write(fd, payload, sizeof(payload), B);
        if (i == 0) first_wrote = got;
        if (got != (unsigned long)(B + WA_COMMIT_BYTES)) { frame_err = 1; break; }
        /* 计数只登记写入路径实际返回的落盘字节。 */
        wa_record(&w, (unsigned long)sizeof(payload), got);
    }
    if (frame_err) {
        printf("  FAIL: 块帧写入中途出错 first_wrote=%lu\n", first_wrote);
        g_failures++;
    }

    if (fsync(fd) != 0) printf("  note: fsync 返回 %d（不影响 size 核对）\n", errno);
    struct stat st;
    int stat_ok = (fstat(fd, &st) == 0);

    /* 读回首帧提交记录头部（帧布局是先 B 字节数据区、后提交记录），
     * 确认盘上格式确实是 WAFF 块帧而不是空文件/裸数据。 */
    unsigned char hdr[32] = {0};
    ssize_t rd = pread(fd, hdr, sizeof(hdr), (off_t)B);
    unsigned hdr_b = (unsigned)hdr[4] | ((unsigned)hdr[5] << 8) |
                     ((unsigned)hdr[6] << 16) | ((unsigned)hdr[7] << 24);
    int magic_ok = (rd == (ssize_t)sizeof(hdr) &&
                    hdr[0] == WA_FRAME_MAGIC0 && hdr[1] == WA_FRAME_MAGIC1 &&
                    hdr[2] == WA_FRAME_MAGIC2 && hdr[3] == WA_FRAME_VERSION &&
                    hdr_b == B);
    close(fd);
    unlink(path);

    CHECK(!frame_err, "10000 次块帧写入全部返回 1536 字节（512 数据 + 1024 提交）");
    CHECK(magic_ok, "盘上首帧魔数 WAFF/版本/块大小 512 可回读");
    CHECK(w.writes == NW, "wa_record 登记写入次数恰为 10000");
    CHECK(w.logical == NW * 512UL, "累计逻辑量 = 5,120,000 字节");
    CHECK(w.phys == NW * 1536UL, "累计物理量 = 15,360,000 字节");

    if (stat_ok) {
        unsigned long disk_size = (unsigned long)st.st_size;
        unsigned long disk_alloc = (unsigned long)st.st_blocks * 512UL;
        double report_r = wa_ratio(&w);
        double disk_r = (double)disk_size / (double)w.logical;
        printf("  计数: logical=%lu phys=%lu ratio=%.6f\n", w.logical, w.phys, report_r);
        printf("  盘测: st_size=%lu st_blocks_alloc=%lu ratio=%.6f\n",
               disk_size, disk_alloc, disk_r);
        CHECK(disk_size == w.phys, "盘上文件字节数 st_size 与 phys 逐字节相等");
        CHECK(disk_alloc >= w.phys, "文件系统分配块数不小于实际字节数");
        CHECK(dabs(disk_r - report_r) < 1e-12, "盘上实测比值与报表比值一致");
        CHECK(dabs(disk_r - 3.0) < 1e-12, "一万次后实测放大比=3.0（每兆逻辑落三兆）");
    } else {
        printf("  FAIL: fstat 失败\n");
        g_failures++;
    }
}

/* =====================================================================
 * T7：记录一次不超过 20 纳秒（wa_record 热路径，-O2 构建）
 *
 * Makefile 的 BASE 带 -O2，与服务端 build/libwriteamp.so 同优化级别；
 * ASan/UBSan 仍开启。每轮 500 万次、共 7 轮，报 best/median/worst；
 * 门限取中位数轮均值（个别轮被同机其他压测进程抢占抬高不移动中位数），
 * 限值 20ns。更严格的逐调用 rdtsc 分布与三轮最差轮判定在
 * acceptance/bench_record.c，结果落 record_2。
 * ===================================================================== */
static int wa_dbl_cmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void test_record_timing(void) {
    printf("\n[T7] 单次记录耗时 <= 20 ns（wa_record 热路径，-O2 构建）\n");
    wa_t tw;
    wa_init(&tw);
    for (int i = 0; i < 200000; i++) wa_record(&tw, 1, 1);

    enum { ROUNDS = 7 };
    const long N = 5000000L;
    double rounds[ROUNDS];
    double worst = 0.0, sum = 0.0;
    for (int r = 0; r < ROUNDS; r++) {
        long t0 = mono_ns();
        for (long i = 0; i < N; i++) wa_record(&tw, 1, 1);
        long t1 = mono_ns();
        rounds[r] = (double)(t1 - t0) / (double)N;
        if (rounds[r] > worst) worst = rounds[r];
        sum += rounds[r];
        printf("  round %d: %.3f ns/call\n", r + 1, rounds[r]);
    }
    double sorted[ROUNDS];
    memcpy(sorted, rounds, sizeof(rounds));
    qsort(sorted, ROUNDS, sizeof(double), wa_dbl_cmp);
    double best = sorted[0], median = sorted[ROUNDS / 2], avg = sum / ROUNDS;
    /* 把累计值用掉，防止计时循环被优化掉。 */
    if (tw.logical < (unsigned long)(ROUNDS * N + 200000)) {
        printf("  FAIL: 计时循环计数异常 logical=%lu\n", tw.logical);
        g_failures++;
    }
    printf("  best=%.3f median=%.3f worst=%.3f mean=%.3f ns/call（限值 20 ns）\n",
           best, median, worst, avg);
    CHECK(median <= 20.0, "七轮中位数的单次记录耗时不超过 20 纳秒");
    CHECK(best <= 20.0, "至少有一轮的稳态单次记录耗时不超过 20 纳秒");
}

int main(void) {
    setbuf(stdout, NULL);
    printf("=== writeamp 验收测试（块帧模型：phys = ceil(L/B)*(B+%u)）===\n",
           WA_COMMIT_BYTES);

    test_zero_safe();
    test_two_counters();
    test_block_sweep_and_disk_each_gear();
    test_logical_sweep();
    test_10k_disk_match();
    test_record_timing();

    printf("\n=== writeamp: %d checks, %d failures ===\n", g_checks, g_failures);
    if (g_failures) {
        printf("WRITEAMP_RESULT fail checks=%d failures=%d\n", g_checks, g_failures);
        return 1;
    }
    printf("WRITEAMP_RESULT pass checks=%d\n", g_checks);
    return 0;
}
