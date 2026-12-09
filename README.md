# mini-buglab9 · 内存碎片整理系统

存储引擎与文件系统组件实验仓（20 个小型组件，缺陷在运行时暴露）。
本任务在遗留 `memcompact`（固定 32 块位图、失败不整理）基础上，交付了一套
**可扩展到 1,000,000 块、带完整性保证、可压测、可服务化**的内存碎片整理系统：

- C 核心引擎 `include/mc_arena.h` / `src/mc_arena.c`（`mca_*` ABI，与遗留 `mc_*` 共存）
- C 验收与基准：`tests/test_mc_accept.c`、`test_mc_scale.c`、`test_mc_stress.c`、`tools/bench_mc_alloc.c`
- 服务端：`server/mc_server.py`（stdlib + ctypes，HTTP API + 静态前端）
- 持久化：SQLite 压缩表 `compaction_records`（`server/mc_pipeline.py`）
- 对象存储：`server/objectstore.py`（本地 bucket/key 后端 + 可选 S3 SigV4）
- 前端控制台：`web/`（碎片率仪表、块占用地图、趋势图、压缩表、对象列表）
- 一键验收：`tools/verify.py` → `artifacts/acceptance-report.md`、`artifacts/verify-results.json`

## 任务书八条硬性要求与证据

| # | 要求 | 实现与证据 |
|---|------|-----------|
| 1 | 碎片总量够时申请成功 | 首次适配失败后，整理（或 auto-compact）使同一申请成功；`test_mc_accept`、E2E `try-alloc` 前后对照 |
| 2 | 整理后碎片合成连续空间 | 整理后空闲段数 = 1、`largest_free == free_total`；13 个档位全部断言 |
| 3 | 整理不改变已占用块 | 句柄 id/长度不变，载荷 `memmove` 后 FNV-1a64 校验一致，测试逐字节复核图案 |
| 4/8 | 整理前后总空闲相等 | C 报告 `free_before==free_after`，SQLite 行与结果 JSON 双重核对 |
| 5 | 申请一次 ≤ 80 ns | `tools/bench_mc_alloc.c`：5 轮 × 100 万次，CPU 延迟中位约 20–30 ns（门限 80），同时报告 wall 中位 |
| 6 | 一万次申请失败率 ≤ 10% | `test_mc_stress`：受控序列 raw 对照复现 **30.1%** 失败（失败时平均空闲 38.5%），auto-compact 托管 **0%**；churn 阶段托管 0%；服务端 `/api/stress` 同样 ≤10% |
| 7 | 块数 32→1,000,000 每档满足前四条 | `test_mc_scale` 13 档（32…1,000,000）逐档断言，release 全程约 0.25 s；ASAN+UBSAN 亦通过 |

集成要求：压缩在**服务端内存路径**上经 ctypes 调用 C 核心；压缩记录落
**数据库压缩表** `compaction_records`；前端经 `GET /api/fragmentation`
显示**碎片率**；整理结果 JSON 进**对象存储**（默认 `var/objectstore`，
`MC_OBJECT_STORE=s3` 可接 MinIO/AWS）。

## 快速开始

```bash
make verify        # 一键：构建 release 核心/验收 → C 八条验收 → 启动服务做 E2E
                   # 报告：artifacts/acceptance-report.md 与 artifacts/verify-results.json
make run-release   # 直接运行 4 个 C 验收程序 + 80ns 基准（-O2，最快）
make run           # ASAN+UBSAN 构建并运行仓库全部测试（含 100 万档，约数分钟）
make lib           # 构建 build/libmemcompact.so（服务端 ctypes 加载）
make serve         # 启动控制台 http://127.0.0.1:8080 （自动建 var/mc.db）
```

控制台操作按 ① 制造碎片布局 → ② 申请大块（整理前失败，日志给出
“空闲总量足够但最大连续段不足”）→ ③ 执行整理（报告五项不变量、写库、传对象）
→ ④ 一万次压测 的顺序复现完整故事。

## 服务端接口

| 方法 | 路径 | 说明 |
|------|------|------|
| GET | `/healthz` | 健康检查 |
| GET | `/api/fragmentation` | 碎片率、空闲/最大连续段/洞数、累计计数（前端主接口） |
| GET | `/api/state` | 块图游程 RLE（大 N 自动降采样桶） |
| POST | `/api/workload` | 构造确定性碎片布局 `{seed}` |
| POST | `/api/try-alloc` | 纯首次适配申请（不自动整理），用于演示整理前失败 |
| POST | `/api/compact` | 执行整理 → 上传结果对象 → 写 `compaction_records` |
| POST | `/api/stress` | 10000 次受控压测（独立 4096 块竞技场，auto-compact） |
| GET | `/api/records` | 压缩表记录（`?limit=`） |
| GET | `/api/objects` / `/api/objects/content?key=` | 对象列表 / 读取对象 |
| GET | `/api/invariants` | C 引擎全量不变量自检 |

环境变量：`MC_HOST MC_PORT MC_BLOCKS(1024) MC_BLOCK_BYTES(16) MC_DB`
`MC_OBJECT_STORE(local|s3) MC_OBJECT_ROOT MC_OBJECT_BUCKET`
`MC_S3_ENDPOINT MC_S3_BUCKET MC_S3_ACCESS_KEY MC_S3_SECRET_KEY MC_S3_REGION`
`MC_LIB`（自定义 `.so` 路径）、`MC_INITIAL_FRAGMENT`。

## 核心设计要点

- **连续块分配**：空闲段索引双向链表 + 节点动态池（索引稳定，扩容不失效）；
  `ext_start/ext_end` 边界映射让释放时 O(1) 定位左右邻段并合并，
  100 万块构造与 churn 为线性量级。
- **整理（compaction）**：存活句柄按当前偏移排序后前向 `memmove`
  （目标地址 ≤ 源地址，重叠安全），更新句柄偏移；重建占用位图与
  唯一空闲段；搬迁后复核 FNV-1a64 校验和；输出完整不变量报告。
- **碎片率**：`fragmentation_rate = 1 - largest_free_run / free_total`
  （0 表示完全连续，1 表示极度碎片化）。
- **遗留基线**：`include/memcompact.h` 的固定 32 块 `mc_t` 保留为“缺陷基线”，
  `tests/test_memcompact.c` 演示其整理补救；新系统统一 `mca_` 前缀，
  两套 API 与全部 19 个既有组件在同一 Makefile 下共存、互不冲突。

## 目录

```
include/mc_arena.h      新引擎 C ABI（统计/报告结构即 ctypes 布局）
src/mc_arena.c          引擎实现
tests/mc_test_util.h    确定性碎片布局/PRNG/图案校验（测试共用）
tests/test_mc_*.c       基线 / 旗舰验收 / 逐档扩展 / 万次压测
tools/bench_mc_alloc.c  80ns 基准（wall+CPU 多轮中位数）
tools/verify.py         一键验收与报告生成
server/                 ctypes 绑定、HTTP 服务、流水线、对象存储、工作负载
web/                    原生 HTML/CSS/JS 仪表盘（无外部依赖）
artifacts/              验收报告、JSON 证据、浏览器渲染截图
var/                    运行期 DB / 对象存储 / 报告日志（gitignore）
```
