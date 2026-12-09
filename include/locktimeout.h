#ifndef LOCKTIMEOUT_H
#define LOCKTIMEOUT_H

/* 锁超时判定器：服务端并发加锁路径上，判定一次锁等待是否已经超时。
 *
 * 时间单位由调用方约定（原始演示用毫秒；服务端建议统一使用
 * CLOCK_MONOTONIC 时钟的纳秒），同一次等待的 start/limit/now 必须
 * 取自同一个单调时钟。
 *
 * 边界语义（验收硬指标）：
 *   已等满设定时长的那一刻（now == start + limit）即判超时；
 *   没等满（now <  超时线）判未超时；
 *   等过之后（now >  超时线）判超时，且重复判定结果保持稳定。
 * 判据是闭区间的 now >= deadline，而不是严格大于——
 * 旧实现写成 (now-start) < limit 并把它当作“是否超时”返回，
 * 极性反了且把等满那一刻排除在外，导致超时判定一晚一拍。
 *
 * lt_expired 是纯比较：不睡眠、不加锁、不发起系统调用，
 * 单次判定为纳秒级开销。每个等待使用独立的 lt_t 实例，
 * 超时线保存在实例内，两个线程同时等待时互不影响。
 */
typedef struct {
    long start;     /* 本次等待起点：lt_begin 传入的 now */
    long limit;     /* 设定的超时时长，与 now 同单位，约定 >= 0 */
    long deadline;  /* 超时线 = start + limit（加法溢出时夹到 long 边界） */
    int  waiting;    /* lt_begin 后置 1；lt_init 后/未开始时为 0 */
} lt_t;

/* 初始化判定器并设定超时时长；对同一实例再次调用可开始新一轮等待。 */
void lt_init(lt_t *l, long limit);

/* 以 now 为等待起点开始一次等待，计算并保存超时线；成功返回 1。 */
int  lt_begin(lt_t *l, long now);

/* 超时判定：返回 1 表示 now 已到达或越过超时线（含刚好等满的那一刻）；
 * 返回 0 表示尚未等满，或该实例尚未 lt_begin。纯函数，可在等待热循环中
 * 高频调用；超时后不再继续等待由调用方的等待循环据返回值退出保证。 */
int  lt_expired(const lt_t *l, long now);

#endif /* LOCKTIMEOUT_H */
