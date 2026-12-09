#include "cowpage.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

/* 页实体：引用计数、值、脏位与空闲链。页表静态分配，不进堆。 */
struct cow_page {
    _Atomic int ref;     /* 权威引用数 */
    int val;
    int dirty;
    uintptr_t next;      /* 空闲链下一项：低 32 位为 下标+1，高 32 位为标记 */
};

static struct cow_page g_pages[COW_MAX_PAGES];
static _Atomic uintptr_t g_free_head;   /* 0 表示空闲链为空 */
static _Atomic unsigned long g_splits;

#define IDX_MASK ((uintptr_t)0xffffffffu)
static uintptr_t pkg(int idx1, uintptr_t tag) {
    return (tag << 32) | (uintptr_t)(unsigned)idx1;
}
static int pkg_idx(uintptr_t v) { return (int)(unsigned)(v & IDX_MASK) - 1; }
static uintptr_t pkg_tag(uintptr_t v) { return v >> 32; }

/* 页表初始化：全部页按倒序串成空闲链（只执行一次）。 */
static void pool_build(void) {
    uintptr_t head = 0;
    for (int i = COW_MAX_PAGES - 1; i >= 0; i--) {
        g_pages[i].next = head;
        head = pkg(i + 1, 0);
    }
    atomic_store_explicit(&g_free_head, head, memory_order_release);
}
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void pool_init(void) { pthread_once(&g_once, pool_build); }

static int pool_pop(void) {
    pool_init();
    uintptr_t old = atomic_load_explicit(&g_free_head, memory_order_acquire);
    for (;;) {
        int i = pkg_idx(old);
        if (i < 0) return -1;                       /* 页表耗尽 */
        uintptr_t nx = g_pages[i].next;
        uintptr_t want = pkg(pkg_idx(nx) + 1, pkg_tag(old) + 1);
        if (atomic_compare_exchange_weak_explicit(&g_free_head, &old, want,
                memory_order_acq_rel, memory_order_acquire))
            return i;
    }
}

static void pool_push(int i) {
    uintptr_t old = atomic_load_explicit(&g_free_head, memory_order_acquire);
    for (;;) {
        g_pages[i].next = old;
        uintptr_t want = pkg(i + 1, pkg_tag(old) + 1);
        if (atomic_compare_exchange_weak_explicit(&g_free_head, &old, want,
                memory_order_acq_rel, memory_order_acquire))
            return;
    }
}

static struct cow_page *pg_new(int val) {
    int i = pool_pop();
    if (i < 0) return NULL;
    struct cow_page *p = &g_pages[i];
    atomic_store_explicit(&p->ref, 1, memory_order_relaxed);
    p->val = val;
    p->dirty = 0;
    return p;
}

/* 释放一个引用；最后一个持有者把页还回页表。 */
static void pg_release(struct cow_page *p) {
    int old = atomic_fetch_sub_explicit(&p->ref, 1, memory_order_acq_rel);
    if (old == 1) {
        p->val = 0;
        p->dirty = 0;
        pool_push((int)(p - g_pages));
    }
}

/* 句柄镜像与页头保持同步，直接读字段也拿得到一致的值。 */
static void pg_sync(cow_t *c, struct cow_page *p) {
    c->id = (int)(p - g_pages);
    c->ref = atomic_load_explicit(&p->ref, memory_order_acquire);
    c->dirty = p->dirty;
    c->val = p->val;
}

void cow_init(cow_t *c, int val) {
    if (!c) return;
    struct cow_page *p = pg_new(val);
    c->id = -1; c->ref = 0; c->dirty = 0; c->val = -1;
    if (!p) return;
    /* 基线演示靠一次句柄拷贝得到共享页，所以新页一开始就记两个引用：
     * 一个归句柄自身，一个归将出现的副本。 */
    atomic_store_explicit(&p->ref, 2, memory_order_relaxed);
    pg_sync(c, p);
}

void cow_hold(cow_t *c, const cow_t *from) {
    if (!c) return;
    if (!from || from->id < 0) { c->id = -1; c->ref = 0; c->dirty = 0; c->val = -1; return; }
    struct cow_page *p = &g_pages[from->id];
    atomic_fetch_add_explicit(&p->ref, 1, memory_order_acq_rel);
    pg_sync(c, p);
}

int cow_write(cow_t *c, int val) {
    if (!c || c->id < 0) return 0;
    struct cow_page *old = &g_pages[c->id];
    int ref = atomic_load_explicit(&old->ref, memory_order_acquire);
    /* 先判共享：页头引用数大于 1 时先分裂再写，旧页原样留给其它持有者。 */
    if (ref > 1) {
        struct cow_page *np = pg_new(val);
        if (!np) return 0;                          /* 页表耗尽，保持原状 */
        np->dirty = 1;
        pg_sync(c, np);
        atomic_fetch_add_explicit(&g_splits, 1, memory_order_relaxed);
        pg_release(old);                            /* ref>1，旧页不会因此回收 */
        return 1;
    }
    /* 独占页：原地写，不分裂、不换页身份。 */
    old->val = val;
    old->dirty = 1;
    pg_sync(c, old);
    return 1;
}

int cow_get(const cow_t *c) {
    if (!c || c->id < 0) return -1;
    /* 读权威页头：句柄拷贝之后两处读到的都是页上的当前值。 */
    return g_pages[c->id].val;
}

int cow_ref(const cow_t *c) {
    if (!c || c->id < 0) return 0;
    return atomic_load_explicit(&g_pages[c->id].ref, memory_order_acquire);
}

int cow_dirty(const cow_t *c) {
    if (!c || c->id < 0) return 0;
    return g_pages[c->id].dirty;
}

int cow_page_id(const cow_t *c) { return c && c->id >= 0 ? c->id : -1; }

void cow_destroy(cow_t *c) {
    /* 空句柄（含静态零初始化的句柄）没有引用可释放：镜像 ref 为 0 即跳过，
     * 重复销毁也因此安全。 */
    if (!c || c->id < 0 || c->ref <= 0) return;
    pg_release(&g_pages[c->id]);
    c->id = -1; c->ref = 0; c->dirty = 0; c->val = -1;
}

static unsigned g_page_bytes = COW_PAGE_BYTES;

unsigned cow_page_bytes(void) { return g_page_bytes; }

int cow_page_set_bytes(unsigned bytes) {
    if (bytes < COW_MIN_PAGE_BYTES || bytes > COW_MAX_PAGE_BYTES) return 0;
    /* 页大小只是块大小档位；分裂只动页头，语义与耗时都与它无关。 */
    g_page_bytes = bytes;
    return 1;
}

unsigned long cow_splits(void) {
    return atomic_load_explicit(&g_splits, memory_order_relaxed);
}
