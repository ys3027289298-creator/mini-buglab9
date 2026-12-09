#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "xattr.h"

static int fails;

static void check(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); fails++; }
}

static uint64_t rng_state = 0x2545F4914F6CDD1DULL;
static uint64_t rnd(void) {
    uint64_t x = rng_state;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    rng_state = x;
    return x;
}

static void make_name(char *buf, size_t len) {
    static const char alpha[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-+";
    for (size_t i = 0; i < len; i++) buf[i] = alpha[rnd() % (sizeof alpha - 1)];
    buf[len] = 0;
}

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

int main(void) {
    static xtab_t t;
    static char nm[65];
    xa_init(&t);

    /* 1. 长度 1..64 全部可写可读，写完立刻读回，同名覆盖取新值，
     *    不同名字互不串。 */
    for (int len = 1; len <= XA_MAXNAME; len++) {
        char a[65], b[65], c[65];
        memset(a, 0, sizeof a);
        memset(b, 0, sizeof b);
        memset(c, 0, sizeof c);
        for (int i = 0; i < len; i++) { a[i] = 'a' + i % 26; b[i] = 'A' + i % 26; }
        memcpy(c, a, (size_t)len); c[0] = (char)(c[0] == 'z' ? 'y' : c[0] + 1);

        int v = 0;
        check(xa_set(&t, a, len) == 1, "len set a");
        check(xa_get(&t, a, &v) == 1 && v == len, "len read a immediately");
        check(xa_set(&t, b, 1000 + len) == 1, "len set b");
        check(xa_get(&t, b, &v) == 1 && v == 1000 + len, "len read b");
        check(xa_get(&t, a, &v) == 1 && v == len, "len a untangled by b");
        check(xa_set(&t, a, 2000 + len) == 1, "len overwrite a");
        check(xa_get(&t, a, &v) == 1 && v == 2000 + len, "len second value wins");
        check(xa_set(&t, c, 3000 + len) == 1, "len set neighbor");
        check(xa_get(&t, a, &v) == 1 && v == 2000 + len, "len a untangled by neighbor");
        check(xa_get(&t, c, &v) == 1 && v == 3000 + len, "len read neighbor");
    }

    /* 2. 连续写一万个随机名字，每个都能按名字读回自己唯一的值。 */
    {
        static char names[10000][65];
        int made = 0, v;
        while (made < 10000) {
            size_t len = (size_t)(rnd() % XA_MAXNAME) + 1;
            make_name(names[made], len);
            /* 一万个互不相同的随机名字 */
            int dup = 0;
            for (int j = 0; j < made; j++)
                if (!strcmp(names[j], names[made])) { dup = 1; break; }
            if (dup || xa_get(&t, names[made], &v)) continue;
            check(xa_set(&t, names[made], made) == 1, "bulk set");
            made++;
        }
        int ok = 1;
        for (int i = 0; i < 10000; i++)
            if (xa_get(&t, names[i], &v) != 1 || v != i) ok = 0;
        check(ok, "10000 attrs all read back with own value");
        check(t.n >= 10000, "attr count");
    }

    /* 3. 压测：热表上写/读的单次耗时。 */
    {
        int v;
        make_name(nm, XA_MAXNAME);
        check(xa_set(&t, nm, 1) == 1, "timing key set");
        check(xa_get(&t, nm, &v) == 1, "timing key present");
        const int N = 200000;
        double t0, t1;

        t0 = now_ns();
        for (int i = 0; i < N; i++) xa_set(&t, nm, i);
        t1 = now_ns();
        double set_ns = (t1 - t0) / N;

        t0 = now_ns();
        for (int i = 0; i < N; i++) xa_get(&t, nm, &v);
        t1 = now_ns();
        double get_ns = (t1 - t0) / N;

        printf("xattr: set %.1f ns/op (<=40), get %.1f ns/op (<=35)\n", set_ns, get_ns);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
        /* 带插桩构建时耗时不可比，只做功能校验；性能以 MODE=none 为准 */
        printf("xattr: sanitizer build, timing not enforced\n");
#else
        check(set_ns <= 40.0, "set under 40ns");
        check(get_ns <= 35.0, "get under 35ns");
#endif
    }

    printf("xattr: %d failure(s)\n", fails);
    return fails != 0;
}
