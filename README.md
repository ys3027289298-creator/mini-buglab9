# mini-buglab9 · 目录项缓存（dcache）LRU 修复与服务化

本仓库是“二十个存储引擎与文件系统组件”的缺陷实验室。本次任务修复其中的
**目录项缓存 `dcache`**：原始实现表满后 `dc_add()` 固定覆盖最后一格
`e[DC-1]`，`dc_lookup()` 虽然维护了 `tick` 却从不参与淘汰 —— 与用得多用得少
无关的槽位覆盖（伪 FIFO）。现象正是任务描述：缓存条数一直满、刚被反复查询的
最早条目照样查不到、压测命中率从约 90% 跌到 30%、一天数百次未命中。

修复后的缓存是 **O(1) 哈希 + 双链表 LRU**，并补齐了服务端文件路径解析、
数据库目录缓存表落库、HTTP API 与展示每条命中次数的前端看板。全部判据由
`scripts/verify.sh` 一键复验并生成 `reports/verify-report.md`。

## 判据与实测（本机 AMD Ryzen 7 9700X，gcc 13.3，O3 + x86-64-v3，固定空闲核）

| 判据 | 要求 | 实测 | 证据 |
|---|---|---|---|
| 满后淘汰最久未查 | LRU 表尾 | cap=4 精确顺序断言通过；12 个容量档快照顺序断言通过 | `tests/test_dcache_lru.c` T1/T3 |
| 刚查过的不被挤掉 | 热集全存活 | 缺陷原场景 f0..f3 各查 5 次后加入 f16..f19，f0..f3 全在、命中数=5、f16..f19 全可见 | T2 |
| 压测命中率 | ≥ 0.85 | 20 万操作/档，16→1,000,000 十二档为 **0.905 ~ 0.998**（最低 cap=64 = 0.905） | T4 / `reports/bench.log` |
| 新加进去的查得到 | 立即命中 | C 断言 + HTTP `/api/dcache/add`→`/lookup` 闭环 | T2/E5 |
| 查询延迟 | ≤ 25 ns/次 | cap=16 九轮×300 万次中位 **≈ 7.0 ns**（短批次最优 6.4 ns） | `BENCH latency=lookup cap=16` |
| 加入延迟 | ≤ 20 ns/次 | cap=16 含满表淘汰路径中位 **≈ 13.2 ns**（更新已有键 ≈ 7.6 ns） | `BENCH latency=add_* cap=16` |
| 容量 16→100 万每档 | 前四条都满足 | 十二档（16/32/64/128/256/512/1024/4096/16384/65536/262144/1000000）全部通过 | T3/T4 |
| 连续加 20 万后最近用的还在 | 留存 | cap=1M：200,000 条全部可查；cap=4096：最后 4096 条（最近加入窗口）全部在、最早一条已淘汰 | T5 |
| 服务端文件路径使用 | dpath | 内置 2589 条路径的服务端目录树，`dpath_resolve` 先查缓存再走树 | `src/dpath.c`、`tests/test_dpath.c` |
| 缓存表落数据库 | 目录缓存表 | SQLite `dcache_entry` 镜像 2048 行，含每条 hit_count；重启暖启动恢复 | `server/dcache_db.py`、E8/E9/E12 |
| 前端按接口显示每条命中次数 | 看板 | `web/index.html` 调 `/api/dcache/entries` 渲染表格+条形+指标卡 | E2/E4 |

> 延迟数字随机器负载波动；`scripts/verify_dcache.py` 会自动选最空闲核并用
> 多轮中位 + 短批次最小两种口径记录，最新一次完整结果见
> [`reports/verify-report.md`](reports/verify-report.md) 与
> [`reports/verify-result.json`](reports/verify-result.json)。

## 设计要点

- **`include/dcache.h` / `src/dcache.c`**：
  - 哈希桶（2 的幂桶数、装载因子 ≤ 0.5）+ 桶内单链，按名 O(1) 定位；
  - 每条目挂 LRU 双链，表头 MRU、表尾 LRU；命中即移表头并 `hits++`；
  - 满表新增只淘汰 LRU 表尾；刚查过的条目在表头一侧，不会被挤掉；
  - 容量 `dc_init_cap(t, cap)` 可配 `1..1,000,000`；旧 `dc_init(t)` 保持默认
    `DC=16` 与原三函数签名，原有 `tests/test_dcache.c` 无需改用法；
  - 热结构 `dcent_t` 固定 64 字节（`name[32]` 与计数/链指针同一缓存行），
    数组 `aligned_alloc(64)`；哈希在 `-march=x86-64-v3` 下用 CRC32 指令，
    否则用带 fmix32 雪崩的便携混合哈希；
  - 提供 `dc_snapshot`（MRU→LRU 行快照）、`dc_get_stats`、`dc_restore`
    （数据库暖启动）、`dc_create/dc_free`（供 ctypes）。
- **`include/dpath.h` / `src/dpath.c`**：模拟服务端目录树
  （`/srv/www`、`/srv/f` 下 2000 个文件、`/data/logs`、`/etc/nginx`、
  `/var/log` 等共 2589 个路径）。`dpath_resolve()` 解析绝对路径时先查
  dcache（键为完整路径 → ino），未命中再逐段走树，成功后回填缓存。
- **`server/dcache_server.py`**：Python 标准库 `http.server` + `ctypes`
  直接加载 `build/libdcache.so`，**API 服务的就是 C 验收的同一个缓存内核**；
  一把 RLock 串行化所有 C 调用；后台每 2 秒把快照整表镜像到数据库，
  SIGTERM/SIGINT 时最终落库；启动时从表暖启动恢复历史命中次数并跑 2 万次
  暖机流量。
- **`server/dcache_db.py`**：默认 SQLite（`data/dcache.db`，零依赖），
  表 `dcache_entry(cache_key PRIMARY KEY, ino, hit_count, lru_rank, ...)`；
  设置 `DCACHE_DSN` 且有 psycopg2 时自动改用 PostgreSQL，DDL 见
  `schema/postgres_dcache.sql`（含命中索引与可选 `dcache_hit_log` 流水表）。
- **`web/index.html`**：零依赖 vanilla 页面。指标卡（容量/条数/命中率
  （85% 达标徽章）/累计命中/淘汰）、每条目录项的命中次数表格（带相对强度
  条形、可点表头排序、可筛选）、单条路径解析测试、2 万/20 万压测按钮、
  清空、2 秒自动刷新、亮/暗主题（遵循 dataviz 调色与可访问性规范）。
  实测渲染截图：`reports/dashboard-light2.png`（浅色）、
  `reports/dashboard-dark2.png`（暗色，`?theme=dark` 深链）、
  `reports/dashboard.png`（含压测面板的整页）。
- **`tests/dc_workload.h`**：C 正确性测试与基准共用的确定性流量模型
  （xorshift64、70% 热集 w_0..w_{H-1}（H=⌊cap/4⌋ 收敛 [4,64]，即“最早加入
  但被反复查询的那批”）、20% 温集、10% 新流式键）与纳秒计时。
- **`baseline/`**：git `12e5f05` 原始缺陷版 `dcache` 的原样副本 + 驱动，
  `scripts/baseline_compare.sh` 可复现“f16..f19 仅 1/4 存活、20 万流后
  最后 16 条仅 1/16”的缺陷证据。

## 快速开始

```bash
# 1) 跑全部 C 测试（ASan+UBSan；含新增 test_dcache_lru / test_dpath）
make run

# 2) O3 性能与档位基准（输出 BENCH 机器可读行）
make bench

# 3) 一键全量验收：C 测试 + 性能判据 + 基线对照 + 服务/DB/API/前端 E2E
bash scripts/verify.sh            # 或 make verify
#    结果：reports/verify-report.md、reports/verify-result.json、reports/*.log

# 4) 启动带看板的服务（自动构建 build/libdcache.so）
python3 -I server/dcache_server.py --port 18080 --cap 2048
#    浏览器打开 http://127.0.0.1:18080/
```

环境变量：`DCACHE_PORT`（默认 18080）、`DC_CAP`（默认 2048）、
`DCACHE_SQLITE_PATH`（默认 `data/dcache.db`）、`DCACHE_DSN`（PostgreSQL）。

### HTTP API 摘要

| 方法 路径 | 作用 |
|---|---|
| `GET  /api/health` | 健康、数据库后端/行数、目录树路径数 |
| `GET  /api/dcache/stats` | capacity/size/hit_rate/hits/misses/evictions |
| `GET  /api/dcache/entries?limit=500` | 当前快照（MRU→LRU），每条 `{rank,name,ino,hits}` |
| `GET  /api/dcache/db/rows` | 数据库 `dcache_entry` 表行 |
| `POST /api/dcache/lookup` | `{"name":"/srv/f/f000000.html"}` 查并计命中 |
| `POST /api/dcache/add` | `{"name":...,"ino":1}` 加入/更新 |
| `POST /api/dcache/resolve` | `{"path":"/srv/f/f000000.html"}` 走服务端路径解析 |
| `POST /api/dcache/traffic` | `{"ops":20000,"mode":"mixed"}` 跑压测并落库 |
| `POST /api/dcache/flush` | 立即镜像快照到数据库 |
| `POST /api/dcache/reset` | 清空缓存与表 |

## 关于其余 19 个组件

本仓库每个组件都带有各自的预置缺陷（“缺陷在运行时暴露”）。`make run` 中
`test_writeamp` 会因 `src/writeamp.c:10` 的除零触发 SIGFPE（退出码 134），
那是 writeamp 组件自己的待修缺陷，与本次 dcache 修复无关；dcache 相关的
三个测试（`test_dcache`、`test_dcache_lru`、`test_dpath`）在 ASan/UBSan 下
全部通过、无泄漏。
