/*
 * tests/test_locktimeout.c —— 锁超时判定器验收测试
 *
 * 逐条对应任务验收项：
 *   [1] 等满设定时长的那一刻判超时（now == start+limit -> 1）
 *   [1] 没等满时判没超时（now <  线 -> 0）
 *   [1] 等过之后判超时（now >  线 -> 1）
 *   [2] 超时之后不再继续等（等待循环到线即退出，线上判定之后零等待动作）
 *   [3] 判一次不超过十纳秒（lt_expired 是纯比较，微基准实测）
 *   [4] 一万次等待之后，超时点全部精确落在线内
 *   [5] 时长从 1us 到 1h 每一档都满足前三条
 *   [6] 两个线程同时等，各自的超时点互不影响
 * 另外 [7] 落地服务端使用形态：每次等待写一条等待记录到等待表（DB 表模型，
 * 写入用互斥串行化），接口把每条记录的等待时长格式化给前端展示。
 */
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <pthread.h>
#include <time.h>

#include "locktimeout.h"

static int g_failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); g_failures++; } \
} while (0)

/* CLOCK_MONOTONIC 单调纳秒时钟，服务端等待路径统一用它。 */
static long mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000000000L + (long)ts.tv_nsec;
}

/* =====================================================================
 * 等待记录表：对应服务端数据库里的 wait 表；wait_api_line 对应查询接口
 * 返回给前端的一行（时长已格式化为可直接显示的字符串）。
 * ===================================================================== */
#define WAIT_CAP 16384
typedef struct {
    long id;          /* 等待记录 ID */
    int  thread_id;   /* 发起等待的线程 */
    long limit_ns;    /* 设定超时时长（纳秒） */
    long waited_ns;   /* 实际等待时长（纳秒） */
    int  timed_out;   /* 1 = 超时结束 */
} wait_row_t;

typedef struct {
    wait_row_t row[WAIT_CAP];
    int n;
    long next_id;
    pthread_mutex_t lock;   /* 模拟数据库写入串行化（连接/表锁） */
} wait_table_t;

static wait_table_t g_waits;

static void wait_table_init(wait_table_t *t) {
    memset(t, 0, sizeof(*t));
    pthread_mutex_init(&t->lock, NULL);
}

static void wait_table_add(wait_table_t *t, int tid, long limit_ns,
                           long waited_ns, int timed_out) {
    pthread_mutex_lock(&t->lock);
    if (t->n < WAIT_CAP) {
        wait_row_t *r = &t->row[t->n++];
        r->id = ++t->next_id;
        r->thread_id = tid;
        r->limit_ns = limit_ns;
        r->waited_ns = waited_ns;
        r->timed_out = timed_out;
    }
    pthread_mutex_unlock(&t->lock);
}

/* 时长自适应格式化：ns / us / ms / s / h，供前端直接显示。 */
static void fmt_duration(long ns, char *buf, size_t sz) {
    if (ns < 1000L) {
        snprintf(buf, sz, "%ldns", ns);
    } else if (ns < 1000000L) {
        snprintf(buf, sz, "%.3fus", ns / 1000.0);
    } else if (ns < 1000000000L) {
        snprintf(buf, sz, "%.3fms", ns / 1000000.0);
    } else if (ns < 3600000000000L) {
        snprintf(buf, sz, "%.3fs", ns / 1000000000.0);
    } else {
        long h = ns / 3600000000000L;
        long rem = ns % 3600000000000L;
        long m = rem / 60000000000L;
        long s = (rem % 60000000000L) / 1000000000L;
        snprintf(buf, sz, "%ldh%02ldm%02lds", h, m, s);
    }
}

/* 等待记录查询接口：输出一行前端可消费的展示数据。 */
static void wait_api_line(const wait_row_t *r, char *buf, size_t sz) {
    char lim[48], wai[48];
    fmt_duration(r->limit_ns, lim, sizeof(lim));
    fmt_duration(r->waited_ns, wai, sizeof(wai));
    snprintf(buf, sz,
             "{\"id\":%ld,\"thread\":%d,\"limit\":\"%s\",\"waited\":\"%s\",\"timed_out\":%d}",
             r->id, r->thread_id, lim, wai, r->timed_out);
}

/* =====================================================================
 * 与服务端等待循环同构的注入时钟循环：每 tick 判一次，未到线推进时钟，
 * 判到超时立即返回落点；*calls 为 lt_expired 判定次数。
 * ===================================================================== */
static long tick_wait(lt_t *l, long start, long limit, long step, long *calls) {
    lt_init(l, limit);
    lt_begin(l, start);
    long now = start;
    long n = 0;
    for (;;) {
        n++;
        if (lt_expired(l, now)) {
            *calls = n;
            return now;
        }
        now += step;
    }
}

/* [1] 边界真值表：报告中的 100ms 场景 + 非零起点 + 未 begin + 零时长。 */
static void test_boundary(void) {
    printf("[1] 边界判据：等满那一刻即超时（验收 1/2/3）\n");

    lt_t l;
    lt_init(&l, 100);            /* 超时线设为 100（毫秒刻度） */
    lt_begin(&l, 0);
    printf("  100ms 线场景: t=50 expired=%d(expect 0), t=99=%d(expect 0), "
           "t=100=%d(expect 1), t=101=%d(expect 1)\n",
           lt_expired(&l, 50), lt_expired(&l, 99),
           lt_expired(&l, 100), lt_expired(&l, 101));
    CHECK(lt_expired(&l, 50) == 0, "等在 50ms（没等满）必须判没超时");
    CHECK(lt_expired(&l, 99) == 0, "差一个刻度没等满仍判没超时");
    CHECK(lt_expired(&l, 100) == 1, "刚好 100ms、等满设定时长的那一刻必须判超时");
    CHECK(lt_expired(&l, 101) == 1, "101ms（等过之后）必须判超时");
    CHECK(lt_expired(&l, 100000) == 1, "远超线后重复判定仍稳定为超时");

    /* 非零起点：判据看相对等待时长，不看绝对时刻。 */
    lt_init(&l, 100);
    lt_begin(&l, 1000000);
    CHECK(l.deadline == 1000100, "超时线 = start + limit");
    CHECK(lt_expired(&l, 1000049) == 0, "非零起点：线上前一刻判未超时");
    CHECK(lt_expired(&l, 1000099) == 0, "非零起点：deadline-1 判未超时");
    CHECK(lt_expired(&l, 1000100) == 1, "非零起点：刚好到线判超时");
    CHECK(lt_expired(&l, 1000101) == 1, "非零起点：过线判超时");

    /* 未 begin 的实例不是一次活动等待，不得误报。 */
    lt_t fresh;
    lt_init(&fresh, 100);
    CHECK(lt_expired(&fresh, 100000) == 0, "lt_begin 之前不得判超时");

    /* limit=0：begin 的瞬间即在线上，闭区间语义下立即超时。 */
    lt_t zero;
    lt_init(&zero, 0);
    lt_begin(&zero, 12345);
    CHECK(lt_expired(&zero, 12345) == 1, "limit=0：起点时刻即超时");
}

/* [2] 超时即停：规范等待循环在 t=100 的判定处退出，
 * 恰有 100 次等待动作（t=0..99），线上判定之后不再等。 */
static void test_stop_after_timeout(void) {
    printf("[2] 超时之后不再继续等（验收 4）\n");

    lt_t l;
    long calls = 0;
    long end = tick_wait(&l, 0, 100, 1, &calls);
    CHECK(end == 100, "逐 tick 循环的超时落点必须正好是线 100");
    CHECK(calls == 101, "共判定 101 次（t=0..100），线上那次之后没有再判定");
    CHECK(lt_expired(&l, 100) == 1 && lt_expired(&l, 101) == 1,
          "循环退出后判据对线上/线后时刻仍报超时，不翻转");

    /* 粗轮询步长 37：采样序列 0,37,74,111，第一个到线点是 111。
     * 这正对应旧压测里“判晚一拍”的观察层现象——判据本身必须保证
     * 采样恰好落在 100 时立即判超时（见 [1]），真实路径再用小切片
     * 睡眠把观察延迟压到微秒级（见 [6]）。 */
    end = tick_wait(&l, 0, 100, 37, &calls);
    CHECK(end == 111 && calls == 4, "粗轮询在第一个 >= 线的采样点停止且只判 4 次");

    /* 生产形态的 while 循环：等待动作只发生在“未超时”分支。 */
    lt_init(&l, 100);
    lt_begin(&l, 0);
    long now = 0;
    long wait_actions = 0;
    while (!lt_expired(&l, now)) {
        wait_actions++;   /* 一次等待：睡眠 / 条件变量 timedwait */
        now++;
    }
    CHECK(now == 100, "while 等待循环在到达线的当刻退出");
    CHECK(wait_actions == 100, "恰好在 t=0..99 执行 100 次等待；t=100 判超时后零等待动作");
}

/* [3] 单次判定成本：大批量纯判定计时，取每批最小值反映无干扰的单次开销。 */
static void test_judge_cost(void) {
    printf("[3] 单次判定开销 <= 10ns（验收 5）\n");
    enum { BATCH = 500000, BATCHES = 24 };
    lt_t l;
    lt_init(&l, 3600000000000L);   /* 1h 线，基准循环里 now 远小于线，返回值恒 0 */
    lt_begin(&l, 0);

    volatile long sink = 0;
    double best_ns = 1e18, sum_ns = 0.0;
    for (int b = 0; b < BATCHES; b++) {
        struct timespec a, c;
        clock_gettime(CLOCK_MONOTONIC, &a);
        long acc = 0;
        for (long i = 0; i < BATCH; i++)
            acc += lt_expired(&l, i);   /* 外部函数调用，编译器无法消去 */
        clock_gettime(CLOCK_MONOTONIC, &c);
        double elapsed_ns = (double)(c.tv_sec - a.tv_sec) * 1e9
                          + (double)(c.tv_nsec - a.tv_nsec);
        double per = elapsed_ns / (double)BATCH;
        if (per < best_ns) best_ns = per;
        sum_ns += per;
        sink += acc;
    }
    printf("  lt_expired 实测: min=%.2f ns/次, avg=%.2f ns/次 (sink=%ld)\n",
           best_ns, sum_ns / BATCHES, (long)sink);

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    /*  sanitizer 插桩构建只负责正确性，10ns 预算针对无插桩原生构建；
     *  插桩下给一个仍能抓住“判据里藏了系统调用/锁/睡眠”的宽松上限。 */
    CHECK(best_ns <= 200.0, "sanitizer 构建下单次判定仍为百纳秒以内的纯比较");
#else
    CHECK(best_ns <= 10.0, "单次判定不得超过 10 纳秒");
#endif
}

/* [4] 一万次等待：每轮独立判定器、独立起点/时长，逐 tick 走到第一个
 * 超时点，要求落点恰好是 start+limit，且边界三邻点全部正确；
 * 每条等待写一行等待记录，表内 waited 必须等于 limit。 */
static void test_ten_thousand(void) {
    printf("[4] 一万次等待：超时点全部落在线内（验收 6）\n");
    enum { N = 10000 };
    int stop_bad = 0, boundary_bad = 0;

    for (int i = 0; i < N; i++) {
        lt_t l;
        long limit = 1 + (i % 128);            /* 1..128 刻度的小档，逐 tick 驱动 */
        long start = (long)(i * 7) % 1000;     /* 非零起点，覆盖绝对偏移 */
        long calls = 0;
        long end = tick_wait(&l, start, limit, 1, &calls);
        if (end != start + limit || calls != limit + 1)
            stop_bad++;
        if (lt_expired(&l, start + limit - 1) != 0 ||
            lt_expired(&l, start + limit) != 1 ||
            lt_expired(&l, start + limit + 1) != 1)
            boundary_bad++;
        wait_table_add(&g_waits, 0, limit, end - start, 1);
    }
    CHECK(stop_bad == 0, "10000 次逐 tick 等待均在 start+limit 精确停止且判定次数精确");
    CHECK(boundary_bad == 0, "10000 组 (<线/=线/>线) 三邻点判定全部正确");

    int table_bad = 0, synthetic_rows = 0;
    pthread_mutex_lock(&g_waits.lock);
    for (int i = 0; i < g_waits.n; i++) {
        if (g_waits.row[i].thread_id == 0) {
            synthetic_rows++;
            if (g_waits.row[i].waited_ns != g_waits.row[i].limit_ns)
                table_bad++;
        }
    }
    pthread_mutex_unlock(&g_waits.lock);
    CHECK(synthetic_rows == N, "等待表写入了 10000 条等待记录");
    CHECK(table_bad == 0, "每条记录的等待时长都恰好等于设定时长（超时点在线上）");
    printf("  完成 %d 次等待，等待表当前 %d 行\n", N, g_waits.n);
}

/* [5] 时长档位：1us / 10us / 100us / 1ms / 10ms / 100ms / 1s /
 * 10s / 1min / 1h（纳秒刻度），每档用注入时钟验证前三条，不真实睡眠。 */
static const long TIERS_NS[] = {
    1000L,             /* 1 us   */
    10000L,            /* 10 us  */
    100000L,           /* 100 us */
    1000000L,          /* 1 ms   */
    10000000L,         /* 10 ms  */
    100000000L,        /* 100 ms （报告场景） */
    1000000000L,       /* 1 s    */
    10000000000L,      /* 10 s   */
    60000000000L,      /* 1 min  */
    3600000000000L,    /* 1 h    */
};
#define N_TIER ((int)(sizeof(TIERS_NS) / sizeof(TIERS_NS[0])))

static void test_tiers(void) {
    printf("[5] 时长 1us..1h 各档均满足前三条（验收 7）\n");
    CHECK(TIERS_NS[0] == 1000L && TIERS_NS[N_TIER - 1] == 3600000000000L,
          "档位表首尾恰好是 1us 与 1h");

    for (int k = 0; k < N_TIER; k++) {
        long L = TIERS_NS[k];
        char name[48];
        fmt_duration(L, name, sizeof(name));

        lt_t l;
        lt_init(&l, L);
        lt_begin(&l, 0);
        int v_less = lt_expired(&l, L - 1);
        int v_at   = lt_expired(&l, L);
        int v_over = lt_expired(&l, L + 1);
        int ok0 = v_less == 0;
        int ok1 = v_at == 1;
        int ok2 = v_over == 1;

        /* 再换非零起点验一遍，排除绝对时刻/起点耦合。 */
        long s = 123456789L;
        lt_init(&l, L);
        lt_begin(&l, s);
        int ok3 = lt_expired(&l, s + L - 1) == 0;
        int ok4 = lt_expired(&l, s + L) == 1;
        int ok5 = lt_expired(&l, s + L + 1) == 1;

        printf("  tier %2d: limit=%-8s (<,=,>)@zero=(%d,%d,%d) @offset all-ok=%d %s\n",
               k + 1, name, v_less, v_at, v_over,
               (ok3 && ok4 && ok5),
               (ok0 && ok1 && ok2 && ok3 && ok4 && ok5) ? "OK" : "FAIL");
        CHECK(ok0 && ok1 && ok2 && ok3 && ok4 && ok5, "该时长档前三条件全部成立");
    }
}

/* [6] 真实时钟等待路径：小切片睡眠 + 截止线判据，到线即返回。
 * 高精度的“恰好在线”由 [1]/[4]/[5] 的注入时钟保证；这里验证真实
 * 调度下永不早于自己的线返回，且超调在宽松上限内（本机高负载）。 */
#define REAL_SLICE_NS   200000L      /* 轮询睡眠切片上限 200us */
#define REAL_TOL_NS     500000000L   /* 调度超调宽松上限 500ms */

static long real_wait(lt_t *l, long limit_ns) {
    long t0 = mono_ns();
    lt_init(l, limit_ns);
    lt_begin(l, t0);
    for (;;) {
        long now = mono_ns();
        if (lt_expired(l, now))
            return now - t0;          /* 到线即停，不再等待 */
        long remain = l->deadline - now;
        if (remain <= 0)
            continue;                 /* 下一轮必判超时 */
        long slice = remain < REAL_SLICE_NS ? remain : REAL_SLICE_NS;
        struct timespec ts;
        ts.tv_sec = (time_t)(slice / 1000000000L);
        ts.tv_nsec = (long)(slice % 1000000000L);
        clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
    }
}

typedef struct {
    int tid;
    long limit_ns;
    int rounds;
    long obs_min;
    long obs_max;
    int bad_early;
    int bad_late;
    pthread_barrier_t *bar;
} worker_arg_t;

static void *worker_real(void *p) {
    worker_arg_t *a = (worker_arg_t *)p;
    pthread_barrier_wait(a->bar);     /* 两个线程同时发起等待 */
    a->obs_min = LONG_MAX;
    a->obs_max = 0;
    for (int r = 0; r < a->rounds; r++) {
        lt_t l;                       /* 每次等待一个栈上独立实例 */
        long obs = real_wait(&l, a->limit_ns);
        if (obs < a->limit_ns)
            a->bad_early++;           /* 早于自己的超时线返回 = 严重错误 */
        if (obs - a->limit_ns > REAL_TOL_NS)
            a->bad_late++;
        if (obs < a->obs_min) a->obs_min = obs;
        if (obs > a->obs_max) a->obs_max = obs;
        wait_table_add(&g_waits, a->tid, a->limit_ns, obs, 1);
    }
    return NULL;
}

static void test_threads_independent(void) {
    printf("[6] 两个线程同时等待：各自超时点互不影响（验收 8）\n");
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, 2);

    /* 三对：差异大档 / 同档 / 微秒档；每线程若干轮真实等待。 */
    const long pairs[3][2] = {
        { 20000000L,  80000000L },   /* 20ms vs 80ms */
        { 50000000L,  50000000L },   /* 同为 50ms */
        { 80000L,     400000L },     /* 80us vs 400us */
    };
    const int rounds[3] = { 16, 16, 32 };

    for (int t = 0; t < 3; t++) {
        pthread_t th[2];
        worker_arg_t args[2];
        for (int i = 0; i < 2; i++) {
            memset(&args[i], 0, sizeof(args[i]));   /* 计数/观测字段从零开始 */
            args[i].tid = 10 + t * 2 + i;
            args[i].limit_ns = pairs[t][i];
            args[i].rounds = rounds[t];
            args[i].bar = &bar;
            pthread_create(&th[i], NULL, worker_real, &args[i]);
        }
        for (int i = 0; i < 2; i++)
            pthread_join(th[i], NULL);

        for (int i = 0; i < 2; i++) {
            printf("  pair%d 线程%d: limit=%lldus 实测 min=%lldus max=%lldus "
                   "early=%d late(>%lldms)=%d\n",
                   t + 1, args[i].tid,
                   (long long)(args[i].limit_ns / 1000),
                   (long long)(args[i].obs_min / 1000),
                   (long long)(args[i].obs_max / 1000),
                   args[i].bad_early, (long long)(REAL_TOL_NS / 1000000),
                   args[i].bad_late);
            CHECK(args[i].bad_early == 0, "真实等待从不早于本线程自己的线返回");
            CHECK(args[i].bad_late == 0, "真实等待超调在宽松调度上限内");
            CHECK(args[i].obs_min >= pairs[t][i], "该线程超时点落在自己的线之后");
        }
        if (pairs[t][0] != pairs[t][1]) {
            char na[48], nb[48];
            fmt_duration(pairs[t][0], na, sizeof(na));
            fmt_duration(pairs[t][1], nb, sizeof(nb));
            printf("  pair%d 两档独立：A 线=%s，B 线=%s，"
                   "实例各自保存截止线，无共享状态\n", t + 1, na, nb);
        }
    }
    pthread_barrier_destroy(&bar);

    /* 确定性交叉验证：两个实例交错判定，时钟域/起点/时长都不同，
     * 各自只认自己的 deadline。 */
    lt_t a, b;
    lt_init(&a, 100);
    lt_begin(&a, 0);            /* A 的线在其时钟 100 */
    lt_init(&b, 30);
    lt_begin(&b, 1000);        /* B 的线在其时钟 1030（起点 1000 + 30） */
    int cross_bad = 0;
    for (long k = 0; k <= 110; k++) {
        long tA = k;           /* A 的时钟从 0 走 */
        long tB = 1000 + k;    /* B 的时钟从 1000 走 */
        if (lt_expired(&a, tA) != (k >= 100)) cross_bad++;
        if (lt_expired(&b, tB) != (k >= 30)) cross_bad++;
    }
    CHECK(cross_bad == 0, "交错使用两个判定器时，各自超时点互不串扰");
}

/* [7] 等待表与接口：记录条数、接口时长渲染（前端显示）、全量可渲染。 */
static void test_wait_api(void) {
    printf("[7] 等待记录落等待表，接口按条显示等待时长（服务端路径）\n");
    /* [4] 10000 条 + [6] 三对线程：16+16+32 轮 × 2 线程 = 128 条 */
    CHECK(g_waits.n == 10000 + 128, "等待表记录数 = 一万次合成等待 + 128 次并发等待");

    wait_row_t demo;
    memset(&demo, 0, sizeof(demo));
    demo.id = 999001;
    demo.thread_id = 7;
    demo.limit_ns = 100000000L;   /* 报告里的 100ms */
    demo.waited_ns = 100000000L;
    demo.timed_out = 1;

    char line[256], dur[48];
    wait_api_line(&demo, line, sizeof(line));
    printf("  接口样例: %s\n", line);
    CHECK(strstr(line, "\"waited\":\"100.000ms\"") != NULL,
          "接口把 100ms 等待时长格式化为前端可显示的 100.000ms");
    CHECK(strstr(line, "\"limit\":\"100.000ms\"") != NULL, "接口同时返回设定时长");
    CHECK(strstr(line, "\"timed_out\":1") != NULL, "接口返回超时结局");

    fmt_duration(500L, dur, sizeof(dur));
    CHECK(strcmp(dur, "500ns") == 0, "亚微秒时长显示为 500ns");
    fmt_duration(1000L, dur, sizeof(dur));
    CHECK(strcmp(dur, "1.000us") == 0, "1us 档位显示为 1.000us");
    fmt_duration(1500000L, dur, sizeof(dur));
    CHECK(strstr(dur, "1.500ms") != NULL, "毫秒小数格式化正确");
    fmt_duration(3600000000000L, dur, sizeof(dur));
    CHECK(strcmp(dur, "1h00m00s") == 0, "1h 档位显示为 1h00m00s");

    int render_bad = 0;
    pthread_mutex_lock(&g_waits.lock);
    for (int i = 0; i < g_waits.n; i++) {
        wait_api_line(&g_waits.row[i], line, sizeof(line));
        if (strstr(line, "\"waited\":") == NULL || strstr(line, "\"limit\":") == NULL)
            render_bad++;
    }
    for (int i = 0; i < 3 && i < g_waits.n; i++) {
        wait_api_line(&g_waits.row[i], line, sizeof(line));
        printf("  前端列表 row[%d]: %s\n", i, line);
    }
    wait_api_line(&g_waits.row[g_waits.n - 1], line, sizeof(line));
    printf("  前端列表 row[last]: %s\n", line);
    pthread_mutex_unlock(&g_waits.lock);
    CHECK(render_bad == 0, "等待表中每条记录都能被接口渲染出时长字段");
}

int main(void) {
    wait_table_init(&g_waits);

    test_boundary();
    test_stop_after_timeout();
    test_judge_cost();
    test_ten_thousand();
    test_tiers();
    test_threads_independent();
    test_wait_api();

    pthread_mutex_destroy(&g_waits.lock);

    if (g_failures != 0) {
        printf("\nlocktimeout: %d CHECK(S) FAILED\n", g_failures);
        return 1;
    }
    printf("\nlocktimeout: all acceptance checks passed "
           "(boundary+stop+<=10ns+10000 waits+%d tiers 1us..1h+2-thread independence+wait API)\n",
           N_TIER);
    return 0;
}
