# 碎片段统计修复 —— 验收说明

## 缺陷与根因

题面现象：回收出来的 **8 个连在一起的空闲块被报成 8 段**，而它们是一整段；
上层按段数判断碎片程度，于是连续回收被误判为严重碎片（压测中碎片率一直报
约 90%，实际只有约 10%），一天误判几十次。

根因在 `src/trim.c` 的 `trim_run()`：修复前对每个空闲块计数
（`if (!t->used[i]) segs++;`），把“块数”当成了“连续段数”。
`tests/test_trim.c` 的题面用例 `mark(4,8)` 打印 `segments=8 (expect 1 segment)`
正是该缺陷的最小复现。

修复：

- `src/trim.c`：`trim_run()` 改为扫描“占用→空闲”跳变，统计极大连续空闲 run；
  新增 `trim_free_count()` 给出空闲块总数。原 API 签名与 `trim_t` 布局不变。
- 新增 `src/frag.c` / `include/frag.h`：可伸缩（N=32..1,000,000）的段统计器，
  段数/空闲量/最长段在每次回收、分配后用“受影响窗口局部重算”增量维护，
  `frag_stats()` 等统计访问器为 O(1)；另提供 O(N) 暴力扫描与段枚举作为预言机。
- Python 服务端经 ctypes 加载 `build/libfrag.so`，与 C 验收共用同一份实现，
  不存在第二套段计数口径。

## 八条硬性条件与证据

| # | 条件 | 证明位置 | 结果 |
|---|------|----------|------|
| 1 | 连续的块算一段 | `tests/test_frag.c::test_legacy_trim`（题面 `mark(4,8)` → 1）、`test_size_sweep` 每档单段断言 | PASS |
| 2 | 分散的块按段数算 | 同上：8 个步长 4 的单块 → 8 段；隔块模式 `ceil(N/2)` 段；成组模式段数=区间数 | PASS |
| 3 | 段数不超过块的个数 | `assert_matches_oracle` 每次断言 `segments <= blocks` 且 `segments <= free_blocks`（630 万+ 检查） | PASS |
| 4 | 回收后空闲总量等于标记的量 | `frag_reclaim` 只对真实状态翻转计数，返回新释放块数；10k 逐步断言 `free_after-free_before==ret`，并与 `frag_scan_free` 对齐；服务端清单含 `marked_equals_freed_delta` | PASS |
| 5 | 统计一次 ≤ 50 ns | `tests/bench_frag.c`（`make bench`，-O2，N=1e6 格局）：`frag_stats` 中位 **≈1.8 ns**（门限 50 ns，退出码门控）；ASan/-O0 测试构建下批均摊约 26 ns | PASS |
| 6 | 一万次回收后段数与实际相符 | `test_10k_reclaims(4096)` 与 `test_10k_reclaims(128)`：各 10000 次随机回收，**每一步**都与暴力扫描对齐，0 不一致 | PASS |
| 7 | 块数 32→1,000,000 每档满足前四条 | `test_size_sweep` 的 18 档：32,48,64,96,128,256,512,1024,2048,4096,8192,16384,32768,65536,131072,262144,524288,1000000，每档做单段/分散/随机+预言机对齐 | PASS |
| 8 | 连续空闲长度 1→整块每档算一段 | N=32 下长度 1..32 × 两个偏移，legacy `trim_run` 与新 `frag` 均全枚举断言恰好 1 段 | PASS |

叙事数字的精确复现（`test_story_numbers` / `scripts/demo.py` /
`POST /api/scenario/story`）：N=1,000,000，100,000 个“9 空闲+1 占用”单元 →
空闲 900,000 块、正确段数 100,000；旧逐块口径碎片率 `900000/1e6 = 0.90`（九成），
正确 run 口径 `100000/1e6 = 0.10`（一成）。微观题面：N=32 回收 [4,12) →
旧报 8 段，正确 1 段。

## 集成链路（任务后半段）

```
前端 web/ (index.html + app.js + styles.css)
   │  fetch /api/*（3s 轮询 + 手动刷新 + 场景按钮）
   ▼
server/app.py  HTTP API（stdlib http.server，ThreadingHTTPServer）
   │
server/engine.py  BlockEngine（RLock 串行）
   ├── server/fragcore.py ──ctypes──► build/libfrag.so ──► src/frag.c, src/trim.c
   ├── BlockVolume  run-data/volume.bin（对象数据按 start_block*block_bytes 落盘）
   ├── server/db.py      SQLite run-data/fragserver.db
   │                        └─ reclaim_records（回收表）/ objects
   └── server/objstore.py  ObjectStore
                            ├─ LocalObjectStore run-data/objstore/reclaim-results/YYYY/MM/DD/rec-*.json
                            └─ S3ObjectStore（可选，FRAG_OBJSTORE=s3，SigV4）
```

- **服务端写入路径使用回收**：`PUT /api/objects/<key>`（原始字节）或
  `POST /api/write`（JSON）→ 按 `ceil(len/block_bytes)` 经 C first-fit 分配连续块、
  数据落块卷；`DELETE /api/objects/<key>` 或覆盖写 → `frag_reclaim` 合并段回收。
- **回收记录落数据库回收表**：每次回收向 SQLite `reclaim_records` 写一行
  （reclaim_id、source、object_key、区间、标记量、实际新释放、回收前后
  free/segments/largest/碎片率、结果对象坐标、完整 manifest）。
- **前端按接口显示碎片率**：`GET /api/fragmentation` 返回
  `{blocks, free_blocks, segments, largest_run, fragmentation_rate, run_density, runs}`；
  仪表盘含指标卡、状态色碎片率仪表（图标+文字标签，不仅靠颜色）、
  按地址比例绘制的块分布 canvas（悬停段详情）、回收记录表、写入/删除演练、
  两个场景复现按钮。
- **回收结果进对象存储**：每次回收生成 `frag-reclaim-result/v1` JSON 清单，
  写入对象存储桶 `reclaim-results`（本地桶/键后端默认，原子发布 + sha256），
  DB 记录 `result_bucket/result_key/result_uri/result_sha256`，
  `GET /api/results/<reclaim_id>` 可回读。

## 运行

```bash
bash scripts/verify.sh        # 一键全量门禁（C 验收 + 50ns 基准 + Python 集成 + 演示）
# 或分步：
make check-frag               # ASan/UBSan 下跑 test_trim + test_frag
make bench                    # -O2 50ns 门限基准
make integration              # 16 个 Python 端到端/管线测试
python3 scripts/demo.py      # 题面/九成一成/万次回收/规模档现场复现
make serve                    # 启动仪表盘 http://127.0.0.1:8080
```

服务配置均可用环境变量覆盖：`FRAG_PORT`、`FRAG_BLOCKS`（可到 1,000,000）、
`FRAG_BLOCK_BYTES`、`FRAG_DB`、`FRAG_OBJSTORE_DIR`、`FRAG_VOLUME`、
`FRAG_RUN_DIR`、`FRAG_OBJSTORE=s3` 及 `FRAG_S3_*`。

## 备注

- 仓库原有的其余 19 个组件（pagereclaim、segpick、writeamp 等）各自的 planted
  缺陷不在本任务范围内，未改动；`make run` 仍会构建并运行全部原有测试。
  其中 `test_writeamp` 在 ASan 下有既有的除零 FPE（基线即如此），与本次修复无关。
- 性能口径：50ns 门限针对 O(1) 统计快照；若每次统计都对 1M 块全扫描，
  实测约 372 µs（见 bench 输出），这正是增量缓存计数存在的原因。
