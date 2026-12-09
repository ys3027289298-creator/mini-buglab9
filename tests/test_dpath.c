#include <stdio.h>
#include <assert.h>
#include <string.h>
#include "dpath.h"
#include "dcache.h"

int main(void) {
    dpath_tree_t *tree = dpath_tree_new();
    assert(tree != NULL);
    size_t n = dpath_path_count(tree);
    printf("dpath: seeded paths=%zu\n", n);
    assert(n > 2500);

    dctab_t t;
    dc_init_cap(&t, 256);

    int ino = -1;
    /* 首次解析未命中并填入缓存，第二次命中 */
    int r1 = dpath_resolve(&t, tree, "/srv/f/f000123.html", &ino);
    printf("dpath: resolve /srv/f/f000123.html -> r=%d ino=%d\n", r1, ino);
    assert(r1 == 0 && ino > 0);
    int first_ino = ino;
    int r2 = dpath_resolve(&t, tree, "/srv/f/f000123.html", &ino);
    assert(r2 == 1 && ino == first_ino);

    /* 根路径：首次解析填入，第二次命中 */
    assert(dpath_resolve(&t, tree, "/", &ino) == 0);
    assert(dpath_resolve(&t, tree, "/", &ino) == 1);
    assert(dpath_resolve(&t, tree, "/srv/www/index.html", &ino) == 0);
    assert(dpath_resolve(&t, tree, "/srv/www/index.html", &ino) == 1);

    /* 不存在的路径返回 -1，且不污染缓存 */
    assert(dpath_resolve(&t, tree, "/no/such/file.html", &ino) == -1);
    assert(dpath_resolve(&t, tree, "/srv/f/nope", &ino) == -1);

    dc_stats_t st; dc_get_stats(&t, &st);
    assert(st.hits >= 3); /* f000123 第二次 + index 第二次 + 根第二次 */
    printf("dpath: cache lookups=%llu hits=%llu size=%u\n",
           (unsigned long long)st.lookups, (unsigned long long)st.hits, st.size);

    /* 小容量 + 大量路径解析：LRU 下不崩溃、计数自洽（ASan 下验证内存） */
    dctab_t small;
    dc_init_cap(&small, 16);
    int hit = 0, miss = 0;
    for (size_t i = 0; i < n; i += 7) {
        int x;
        int r = dpath_resolve(&small, tree, dpath_path_at(tree, i), &x);
        if (r == 1) hit++; else if (r == 0) miss++;
    }
    dc_get_stats(&small, &st);
    printf("dpath: cap16 sweep miss=%d hit=%d evict=%llu size=%u\n",
           miss, hit, (unsigned long long)st.evictions, st.size);
    assert(st.size == 16);
    dc_destroy(&small);
    dc_destroy(&t);
    dpath_tree_free(tree);
    printf("test_dpath OK\n");
    return 0;
}
