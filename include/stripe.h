#include <stddef.h>
/* 条带化：按块号落到不同的条带。 */

/* 支持的最大条带数（配置可在 1..STRIPE_MAX 之间调整）。 */
#define STRIPE_MAX 1024

/* 条带表：落库的条带表，记录每个条带接到的块数。 */
typedef struct {
    int nstripes;                 /* 当前生效的条带数，始终 >= 1 */
    unsigned long count[STRIPE_MAX]; /* 每个条带累计接到的块数 */
} stripe_tab_t;

/* 块号 blk 落到的条带号，结果恒在 [0, nstripes-1]。
 * nstripes <= 0 视为非法，按单条带处理返回 0，绝不触发除零。 */
int stripe_of(unsigned long blk, int nstripes);

/* 块号 blk 落到的条带号是否落在 [0, nstripes-1]。 */
int stripe_ok(unsigned long blk, int nstripes);

/* 初始化条带表，nstripes 非法（<1 或 >STRIPE_MAX）时失败返回 0。 */
int stripe_init(stripe_tab_t *t, int nstripes);

/* 热更新条带数并立刻生效；非法值返回 0 且保持原配置不变。
 * 调整后计数清零，后续块按新条带数落位。 */
int stripe_config(stripe_tab_t *t, int nstripes);

/* 把一个块落到对应条带，返回条带号；表为空（nstripes<1）时返回 -1。 */
int stripe_place(stripe_tab_t *t, unsigned long blk);

/* 某个条带累计接到的块数；idx 越界返回 0。 */
unsigned long stripe_count(const stripe_tab_t *t, int idx);
