#ifndef CONSREAD_H
#define CONSREAD_H

#include <stddef.h>

/*
 * 一致性读（按版本快照读）。
 *
 * 缺陷复现（旧实现）：cr_get 只按 key 匹配、完全不看 ver，
 * 连续写两版之后按第 1 版读会拿到第 2 版的值；单次调用还永远返回成功。
 *
 * 本实现的契约（验收八条）：
 *   1. cr_get(key, ver) 必须返回该 (key, ver) 当时写入的值；版本值按值保存，
 *      后续写入/缓冲区复用都不可能改写旧版本；
 *   2. 键或版本不存在时 cr_get 返回 0，且不修改 *val；
 *   3. 同一键写三次，三个版本各读到各自的值；
 *   4. 热路径每次读的批量平均耗时 <= 50ns（-O2，见 tests/test_consread_perf.c）；
 *   5. 一百万个随机 (key,ver) 取值与写入历史逐一对应；
 *   6. 版本号 1..1,000,000 每个档位都满足前三条（tests/test_consread_accept.c）；
 *   7. 键数 1..10,000 每个档位都满足前两条；
 *   8. 版本按序写入与乱序写入得到完全一致的结果（查找只认 (key,ver)）。
 *
 * 数据结构：键表为开址哈希；每个键优先使用“下标即版本号”的稠密直取数组
 * （1..N 连续版本时一次下标命中，纳秒级），版本号稀疏/乱序且跨度巨大时
 * 自动迁移到每键开址版本哈希。两种索引都只保存不可变的版本记录。
 */

/* 出厂接口的旧记录形态，保留以兼容按字段访问的老测试。 */
typedef struct {
    int key;
    int val;
    unsigned ver;
    int used;
} cret_t;

/*
 * 出厂表类型。e[16]/n 保留旧布局；可扩展引擎（cr_engine_t*）挂在 priv，
 * 由 cr_init 创建、cr_destroy 释放。栈上声明后必须先 cr_init。
 */
typedef struct crtab {
    cret_t e[16];
    int n;
    void *priv;
} crtab_t;

/* 初始化一张空版本表（可重复初始化同一对象，先 cr_destroy 再 cr_init）。 */
void cr_init(crtab_t *t);

/* 释放引擎与全部版本记录；调用后 t->priv 为 NULL。 */
void cr_destroy(crtab_t *t);

/*
 * 写入一个版本。成功返回 1；同一 (key,ver) 已存在时按更新处理（与出厂语义一致）。
 * 动态扩容，容量上限仅受内存约束（验收规模：10000 键、单键 100 万版本）。
 * 内存不足返回 0。
 */
int cr_put(crtab_t *t, int key, int val, unsigned ver);

/*
 * 按版本一致性读。命中返回 1 并把该版本当时的值写入 *val；
 * 键/版本不存在或参数非法返回 0，且不写 *val。
 */
int cr_get(const crtab_t *t, int key, unsigned ver, int *val);

/*
 * 列出某键的全部版本，按 ver 升序填入 vers/vals（最多 max 条）。
 * 返回该键版本总数；若数组容量不足，只填前 max 条（升序）。
 * vers/vals 为 NULL 时只返回总数。
 */
int cr_list(const crtab_t *t, int key, unsigned *vers, int *vals, int max);

/* 观测计数（供验收/运维输出）。 */
typedef struct {
    unsigned long long puts;     /* cr_put 调用次数 */
    unsigned long long keys;      /* 当前不同键数 */
    unsigned long long versions;  /* 当前不同 (key,ver) 版本数 */
    unsigned long long dense_keys;/* 使用稠密直取索引的键数 */
    unsigned long long sparse_keys;
} cr_stats_t;

void cr_stats(const crtab_t *t, cr_stats_t *out);

#endif /* CONSREAD_H */
