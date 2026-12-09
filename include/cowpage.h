#include <stddef.h>
/* 写时复制：共享页在写之前先分裂。
 *
 * 数据模型
 * - 页是引用计数的实体：页头里有引用数 ref、值 val、脏位 dirty。
 * - cow_t 是句柄，按值拷贝即得到第二个持有者（沿用基线的演示方式
 *   cow_t b = a;）。因此新页在 cow_init 之后处于“两个引用”的状态：
 *   一个在句柄自身，一个给它的副本。真正独占的页引用数为 1（分裂后
 *   的写者就是这种状态），独占写原地完成，不再分裂。
 * - 句柄里的 ref/dirty/val 与页头同步，便于直接读字段；跨副本的权威
 *   引用数用 cow_ref 读页头。
 * - 写共享页（页头 ref > 1）：写者先分出一块新页（旧页内容原样留给
 *   其它持有者），再在新页上落值；旧页引用数减一。写独占页不分裂。
 * - 分裂只动页头，不搬页数据，所以写是 O(1)，页大小从 4 MiB 到 64 MiB
 *   每一档都不改变耗时与语义。
 */

/* 页大小档位：默认 4 MiB，可在包含本头之前 #define COW_PAGE_BYTES 覆盖，
 * 也可在运行时用 cow_page_set_bytes 逐档调整（4..64 MiB 每一档）。 */
#define COW_MIN_PAGE_BYTES ((unsigned)(4u << 20))
#define COW_MAX_PAGE_BYTES ((unsigned)(64u << 20))
#ifndef COW_PAGE_BYTES
#define COW_PAGE_BYTES COW_MIN_PAGE_BYTES
#endif

/* 页表容量：常驻页上限，静态预分配，销毁的页回池复用。 */
#ifndef COW_MAX_PAGES
#define COW_MAX_PAGES 262144
#endif

typedef struct { int ref; int dirty; int val; int id; } cow_t;

/* 初始化句柄：页值 val、脏位 0、引用数 2（句柄自身 + 待出现的副本）。 */
void cow_init(cow_t *c, int val);

/* 由一个已有句柄派生新持有者，页引用数加一。 */
void cow_hold(cow_t *c, const cow_t *from);

/* 写句柄指向的页：共享页先分裂再写，独占页原地写。
 * 返回 1 成功；句柄为空或页表耗尽返回 0。 */
int  cow_write(cow_t *c, int val);

/* 读句柄指向的页当前的值；句柄为空返回 -1。 */
int  cow_get(const cow_t *c);

/* 句柄所指页的权威引用数（跨副本一致）；句柄为空返回 0。 */
int  cow_ref(const cow_t *c);

/* 句柄所指页自上次分裂以来是否被写过；句柄为空返回 0。 */
int  cow_dirty(const cow_t *c);

/* 句柄所指页的身份（页表下标）；写独占页不变，分裂后写者换新身份；
 * 句柄为空返回 -1。 */
int  cow_page_id(const cow_t *c);

/* 释放一个持有者的引用；页引用数降到 0 时回池复用。 */
void cow_destroy(cow_t *c);

/* 当前页大小配置（字节）。 */
unsigned cow_page_bytes(void);

/* 调整页大小配置，支持 COW_MIN_PAGE_BYTES..COW_MAX_PAGE_BYTES 每一档。
 * 非法值返回 0 且保持原配置。 */
int cow_page_set_bytes(unsigned bytes);

/* 累计分裂次数；写独占页不增加它。 */
unsigned long cow_splits(void);
