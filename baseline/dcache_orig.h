/*
 * 基线对照：任务提交 12e5f05 中【原始缺陷版】include/dcache.h 的原样副本
 * （仅文件名改为 dcache_orig.h，内容未改）。
 * 缺陷：DC=16 定长数组；dc_lookup 维护 tick 但 dc_add 满表后固定覆盖 e[DC-1]，
 * tick 从不参与淘汰。
 */
#include <stddef.h>
/* 目录项缓存：按名字查，命中计数。 */
#define DC 16
typedef struct { char name[32]; int ino; int used; unsigned tick; } dcent_t;
typedef struct { dcent_t e[DC]; int n; unsigned now; } dctab_t;
void dc_init(dctab_t *t);
int  dc_lookup(dctab_t *t, const char *name, int *ino);
void dc_add(dctab_t *t, const char *name, int ino);
