# 事务自冲突修复 —— 验收说明（txnconflict）

## 缺陷与根因

题面现象：同一个事务里对同一个键写两次，提交时被判成冲突、事务提交不上；
压测中约三成事务因此失败，冲突计数把这些误判全部记成“并发冲突”。

根因在种子实现 `src/txnconflict.c` 的 `txn_conflict()`：

```c
for (int i = 0; i < t->n; i++)
    for (int j = 0; j < t->n; j++)
        if (i != j && t->r[i].key == t->r[j].key) return 1;
```

它对整张表做记录两两比较，**只比键、不比事务**。同一事务的两条同键记录
（`i != j`）互相命中，于是“自己跟自己冲突”。题面最小复现
`tests/test_txnconflict.c`（事务 1 两次写键 5）修复前打印
`conflict=1 (expect 0)`。

修复分两层，全链路同一套冲突口径：

1. **种子 API 最小修复**（`src/txnconflict.c`，头文件与函数签名、`txtab_t`
   布局不变）：`txn_conflict(t, txn)` 只遍历**当前事务**的写记录，且只与
   **别的事务**在同一键上的记录比较。已提交事务的记录仍保留在表中
   （`txn_commit` 只置 `commit` 标志、不删记录），所以 R4 天然成立。
2. **可伸缩引擎**（新增 `include/txnengine.h` / `src/txnengine.c`）：
   两张开放寻址哈希表——`(txn,key)` 边集合 + 键索引（键→首写事务/写者数），
   容量倍增、负载因子 0.7 重哈希，判定期望 O(1)，没有种子结构 `r[32]` 的
   32 条上限。C 验收、密档扫描、100ns 基准与 Python 服务端（ctypes 加载
   `build/libtxnengine.so`）共用这一份实现，不存在第二套判定口径。

## 冲突语义（与任务四条判据一一对应）

| 判据 | 语义 | 引擎结论 |
|---|---|---|
| R1 | 同一事务多次写同一键 | `(txn,key)` 边已存在 → `TE_VERDICT_SELF`，只计自写次数，**不产生冲突事件** |
| R2 | 两个不同事务写同一键 | 边不存在且键索引已有条目 → `TE_VERDICT_CONFLICT`，对手为键的首写事务 |
| R3 | 两个事务写不同键 | 键集合不相交 → `te_pair_conflict=0` / `CLEAN` |
| R4 | 已提交事务与新事务写同键 | 提交不清写集，键条目 `first_txn` 永久保留 → 新事务仍判 `CONFLICT`，事件 `peer` 指向已提交锚点 |

冲突关系是对称的（`te_pair_conflict` 按写集相交计算，冲突两端都置关系标志）；
写入路径策略为“后来者失败”：首次触碰有主键的新事务被置 `conflict` 状态、
落冲突记录、提交被拒；先写者（常已提交）状态不变，其提交日志正常入对象存储。

## 硬性指标与实测证据

一键门禁：`bash scripts/verify.sh`（退出码 0 即全过）。下表数字均来自本次
在本机（Ubuntu 24.04 / WSL2，gcc 13.3，Python 3.12）的实际运行。

| # | 要求 | 证明位置 | 实测结果 |
|---|---|---|---|
| 1 | 同事务内多次写不算冲突 | `tests/test_txn_accept.c [1][3][4]`、`src/txnconflict.c` | 题面用例输出 `conflict=0 (expect 0)`；38026 项断言 0 失败（ASan+UBSan）；万事务压测中 3036 次自重复全部判 `self`，自冲突事件 0 |
| 2 | 两事务写同键算冲突 | `test_engine_basic`、`tier_n_run`、Python `test_04` | `te_write(2,k)` 返回 `CONFLICT peer=1`；HTTP `POST /api/txns/<id>/write` 返回 409 且 `peer_txn_id` 正确 |
| 3 | 两事务写不同键不算冲突 | `tier_k_run` 的分区断言、`test_05` | K 档中 A 写 `1..⌊K/2⌋`、C 写其余键，`te_pair_conflict(1,3)==0`；每档逐键核对写者数 |
| 4 | 已提交事务与新事务冲突要判出 | `test_legacy_api` R4、`test_engine_basic`、`test_api.test_04` | 锚点提交后新事务写同键 → 冲突事件 `peer=1` 且对手状态 `committed`；真实 HTTP 响应含 `"peer_status": "committed"` |
| 5 | 判一次 ≤ 100 ns | `tests/bench_txnconflict.c`（`make bench`，-O2，rdtsc 单次计时 + 定核 + TSC 标定） | 冲突判定 **p99 = 40.00 ns**（独立运行）；verify 全链路负载下 p99 = 59.74 ns；批量摊薄 21.93 ns/call；门限退出码 0 |
| 6 | 一万次事务后判定与实际相符 | `test_story_10k`（C 独立预言机）、`scripts/demo.py` 场景二（服务层） | C：N=10000、键池 2000，预言机事件 12975 = 引擎事件 12975，逐事务关系对账不符 0；服务层 N=10000：事件 3881 = 预言机 = SQLite 冲突行数，`relation_mismatches=0`、`bad_conflict_pairs=0`、`reconciled=true`，用时 17.2s |
| 7 | 事务数 1→10000 每档满足前四条 | `tests/txn_tiers.c` → `tier_n_run`（`make tiers`，-O2 全密档） | **10000/10000 档通过**（37.5s）；每档精确事件数 = N-1，累计 49,995,000 = Σ(N-1)；ASan 套件另跑 17 个稀疏代表档（含 N=10000） |
| 8 | 键数 1→20000 每档满足前三条 | `tests/txn_tiers.c` → `tier_k_run`（`make tiers`） | **20000/20000 档通过**（67.2s）；每档逐键核对写者数与 pair 关系，累计事件 39,999（K=1 为 1，其余每档 2）；ASan 套件含 K=20000 端点档 |
| 9 | 冲突在服务端写入路径判 | `server/app.py` 路由、`server/service.py::write` | 每次 `POST /api/txns/<id>/write` 在服务端经 ctypes 调 C `te_write` 当场判定；冲突当次请求即 409 并落库，不是延迟到提交 |
| 10 | 冲突记录落数据库的事务表 | `server/db.py`（SQLite） | `transactions` 事务表（status/conflict_peer/conflict_key/conflict_count）+ `conflicts` 冲突表（txn_id/peer_txn_id/key/phase/detail）+ `txn_writes`；Python 测试直连 sqlite 校验行数与字段 |
| 11 | 前端按接口显示每个事务状态 | `web/index.html` + `web/app.js` + `web/styles.css` | 仪表盘 2.5s 轮询 `/api/txns`、`/api/conflicts`、`/api/stats`；状态徽章（进行中/已提交/冲突/已中止，图标+文字+颜色三重编码）、事务表、冲突表、日志表、详情、压测图表；Chrome 131 无头实测浅色/深色与点击压测均正常 |
| 12 | 提交日志进对象存储 | `server/objstore.py`、`server/service.py::commit` | 每次成功提交生成 `txn-commit-log/v1` JSON 清单，原子写入桶 `txn-commit-logs` 的 `commits/YYYY/MM/DD/txn-<id>-<ts>.json`（sha256），`commit_logs` 表记坐标；默认本地对象存储，`TXN_OBJSTORE=s3` 启用标准库 SigV4 的 S3/MinIO 后端；万事务演示 6119 份日志回读 sha 全部一致 |

## 复现题面“三成失败”的数字

服务层万事务压测（`python3 scripts/demo.py`，种子 20261210，
N=10000，约 30% 事务含同键重复写、40% 写 64 个共享键之一）：

```
self_dup_txns=3036 (30.36%)          # 与题面“三成”一致，正是旧谓词会误判的事务类
verdict_counts = clean 10064 / self 3036 / conflict 3881
conflict_events=3881  db_conflict_rows=3881  oracle_conflict_events=3881
relation_mismatches=0  bad_conflict_pairs=0  self_pair_conflicts=0
committed_txns=6119  conflicted_txns=3881
commit_logs_readback_ok=6119  bad=0  reconciled=True
```

修复后这 3036 个自重复事务的第二次同键写全部判 `self` 并正常提交；
3881 个真实跨事务冲突由独立预言机（工作计划生成的写集）逐事件、逐事务对账。
前端“运行压测与预言机对账”按钮（默认 N=1000，可调到 10000）实时展示
旧缺陷误判柱（红）与修复后自冲突柱（绿，0）及全部对账 chip。

## 目录与运行

```
src/txnconflict.c        种子 API 的根因修复（最小改动，签名/布局不变）
include/txnengine.h      可伸缩冲突引擎 API
src/txnengine.c          O(1) 双哈希判定 + 冲突/写入日志 + 计数
tests/test_txn_accept.c  ASan/UBSan 验收：R1-R4、万事务预言机、稀疏档位
tests/txn_tier_lib.h     N/K 档位确定性场景 + 断言（验收与密档共用）
tests/txn_tiers.c        全量密档 N=1..10000、K=1..20000（-O2）
tests/bench_txnconflict.c 100ns 单次判定 rdtsc 门禁（-O2）
server/                  Python stdlib 服务：app(HTTP) / service(编排+压测)
                         db(SQLite) / objstore(本地+S3 SigV4) / txncore(ctypes)
web/                     前端仪表盘（无依赖 vanilla JS + CSS，浅/深色）
tests_py/                11 个 Python 集成测试（HTTP 端到端 + ctypes 预言机 + 对象存储）
scripts/verify.sh        一键全量门禁
scripts/demo.py         题面复现 + 万事务服务层演示 + 基准
scripts/live_smoke.sh    真实 HTTP 冒烟（动态端口 + curl 走 R1-R4）
```

```bash
bash scripts/verify.sh        # 全量验收（C 门禁 + 密档 + 100ns + Python + 演示）
make run                     # 原有命令：构建并运行全部 21 个测试程序（ASan）
make check-txn               # 只跑 txnconflict 种子用例 + 新验收套件
make tiers                   # 全量密档扫描（约 105s）
make bench                    # 100ns 延迟门限
make integration             # Python 11 项集成测试
make serve                    # 启动仪表盘 http://127.0.0.1:8080
bash scripts/live_smoke.sh    # 真实 HTTP 冒烟（自动选空闲端口）
```

HTTP 接口：`POST /api/txns`、`POST /api/txns/<id>/write`、
`POST /api/txns/<id>/commit|abort`、`GET /api/txns[?status=]`、
`GET /api/txns/<id>`、`GET /api/conflicts`、`GET /api/commit-logs`、
`GET /api/results/<txn_id>`（对象日志回读+sha 校验）、
`POST /api/scenario/stress {n,seed}`、`GET /api/stats`、`GET /api/health`。

## 环境备注

- 默认 `MODE=asan`（ASan+UBSan）下验收套件 0 失败、无内存/未定义行为报告。
- 本机 WSL2 内核下 ThreadSanitizer 运行时报
  `FATAL: ThreadSanitizer: unexpected memory mapping`（TSAN 影子内存与该内核
  映射不兼容，属环境问题）；C 引擎本身无线程，服务端由一把 RLock 串行化
  ctypes 调用，并发面在 Python 层且有 HTTP 集成测试覆盖。
- 仓库其余 19 个组件各自保留种子里的独立缺陷演示（例如 `test_writeamp`
  在零逻辑量时触发除零 FPE），与本任务无关，未作改动；本任务的验收入口
  （`make check-txn` / `scripts/verify.sh`）只覆盖 txnconflict 交付面。
