#include <stddef.h>
/* 页回收：按引用计数与访问位回收。 */
/* 容量档位：默认 16，保持实验室初始配置；验收时可用 -DPG=<页数>
 * 或在包含本头之前 #define PG <页数> 覆盖，支持 16 到 1000000 各档。
 * 注意：同一测试单元编译 src/pagereclaim.c 与测试时必须使用相同的 PG。 */
#ifndef PG
#define PG 16
#endif
typedef struct { int ref; int accessed; int used; } pgent_t;
typedef struct {
    pgent_t e[PG];
    int hint;   /* 分配游标：pgr_alloc 从这里环形找空闲槽，批量填充为 O(PG) 而非 O(PG^2) */
} pg_tab_t;
void pgr_init(pg_tab_t *t);
int  pgr_alloc(pg_tab_t *t);
int  pgr_reclaim(pg_tab_t *t, int n);
int  pgr_used(const pg_tab_t *t);
/* 引用计数协议：进程持有页时 pgr_ref，释放时 pgr_unref；
 * ref 降到 0 表示已无持有者，该页才允许被 pgr_reclaim 回收。
 * 也允许测试/上层直接改写 e[i].ref（与初始演示一致），回收以该权威值为准。 */
int  pgr_ref(pg_tab_t *t, int i);
int  pgr_unref(pg_tab_t *t, int i);
