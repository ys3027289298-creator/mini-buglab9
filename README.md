# mini-buglab9 · 写放大（writeamp）统计修复

仓库里有 20 个存储引擎与文件系统组件，缺陷在运行时暴露。本任务对应
`writeamp` 组件，交付一套从 C 热路径计数、验收测试、服务端写入路径、
SQLite 统计表、HTTP 接口到前端面板和对象存储原始计数的完整链路。

## 原来的问题

`src/writeamp.c` 里物理计数直接照抄逻辑计数（`w->phys += logic`），
所以逻辑写 1000 物理也报 1000、逻辑一万物理还是一万，报表放大比恒为 1；
而真实写入路径按块落盘，小块下每写 512 B 要落 512 B 数据加 1024 B
提交记录，每兆逻辑实际落三兆。`wa_amp()` 还用整数直接相除，逻辑量为
零时触发除零。容量规划按 1:1 做，盘少配一半，压测盘写满而报表显示
还空六成。

## 修复后的口径

两个原始计数是唯一事实来源：`logical`（逻辑字节）与 `phys`（实际落盘
字节），放大比永远由二者相除得到。

块帧模型（C 核心、服务端 FFI、验收探针共用同一格式）：块大小为 `B`、
一次写入逻辑长度为 `L` 时，`nb = ceil(L/B)` 个数据块，每块在盘上占
`B` 字节数据区（末块零填充）加 `1024` 字节提交记录（魔数、块号、
长度、CRC32）：

```
physical = nb * (B + 1024)
```

- `B=512, L=512`：physical=1536，ratio=3.0，复现“每兆落三兆”；
- `B` 从 512 B 增到 1 MiB（十二档），ratio 依次为
  `3.000, 2.000, 1.500, 1.250, 1.125, 1.0625, 1.03125, 1.015625,
  1.007812, 1.003906, 1.001953, 1.000977`，严格下降；
- `wa_ratio()` 是浮点比值，`logical==0` 返回 `0.0`；旧接口 `wa_amp()`
  零流量返回 `0`，不再 SIGFPE；
- 热记录函数 `wa_record()` 只做两次累加，`-O2` 下批量计时中位数约
  2–4 ns，即便同机压测把负载打到几十，七轮中位数仍远低于 20 ns 限值
  （ASan+UBSan 构建下亦然，见 record_1/record_2）；
- `wa_frame_write()` 把块帧真正写进文件，计数的 `phys` 与
  `fstat().st_size`、系统 `stat`、`du` 逐字节相等；一万次 512 B 写入后
  四方都是 15,360,000 字节，比值 3.0。

## 一键验收（只需 gcc 与 Python 3 标准库，无外部依赖）

```bash
make acceptance
```

等价于依次执行 `bash acceptance/run_acceptance.sh`，在
`artifacts/acceptance/` 产出六份各自带 `VERDICT` 的实测记录：

| 记录 | 核对内容 |
|---|---|
| `record_1_unit_gates.txt` | `tests/test_writeamp.c` 76 项断言，ASan+UBSan 与 plain 两种 `-O2` 构建全过、零 sanitizer 诊断 |
| `record_2_timing_20ns.txt` | `acceptance/bench_record.c` 三轮 -O2 计时：批量时钟最差轮均值与 rdtsc 逐调用分布 |
| `record_3_disk_10k.txt` | 一万次写入：C 计数 / fstat / stat / du 四方字节对齐 |
| `record_4_block_sweep.txt` | 512 B–1 MiB 十二档比值表、每档真实落盘抽查、awk 单调判定 |
| `record_5_logical_sweep.txt` | 逻辑量 0–1 MiB 共 274 档（含边界奇数）与零流量安全摘录 |
| `record_6_server_e2e.txt` | 服务/SQLite/API/对象存储/前端 14 项端到端核对 |
| `SUMMARY.txt` | 六份记录结论汇总 |
| `dashboard_overview.png` | 面板实际渲染截图 |

也可以分步跑：

```bash
make test-writeamp     # ASan+UBSan(-O2) 构建并运行 76 项验收
make bench-writeamp    # 20 ns 计时基准
make disk-writeamp    # 万次盘测探针
python3 -I server/verify_e2e.py
```

## 启动服务端与前端面板

```bash
make serve            # 先构建 build/libwriteamp.so，再启动服务
# 或：python3 server/wa_server.py --host 127.0.0.1 --port 18080 \
#         --home server/runtime
```

打开 <http://127.0.0.1:18080/> 即是中文监控面板：KPI 卡（累计逻辑/物理、
整体放大比、批次数）、十二档块大小放大比 SVG 柱状图（悬停看两个计数）、
每批明细表与原始计数对象链接，页面上可直接触发块扫描和一万次压测。

HTTP 接口：

- `GET /api/health`：服务与十二档齿轮；
- `GET /api/stats`：全部批次的逻辑/物理总数与总比值（两总数相除，零安全）；
- `GET /api/batches?limit=500`：每批一行放大比 + 汇总；
- `POST /api/batches`：`{"block_size":512,"write_len":512,"write_count":10000}`
  或 `{"block_size":4096,"writes":[100,200]}` 或
  `{"block_size":4096,"logical_bytes":1048576}`；
- `POST /api/sweep`：服务端跑 512 B–1 MiB 十二档扫描；
- `POST /api/stress`：一万次写入压测；
- `GET /api/raw/<batch_id>`：从对象存储取回该批逐条原始计数 JSON。

运行态全部在 `--home` 目录（默认 `server/runtime/`，已被 `.gitignore`
忽略）：

```
server/runtime/
  data/wa_data.bin                  # 真实块帧数据文件（物理落盘）
  db/wa_stats.sqlite3               # 统计表 wa_batch_stats（每批一行）
  objects/wa-raw-counts/raw/...     # 原始逐次计数对象（bucket/key + sha256 元数据）
```

对象存储是标准库实现的本地 bucket/key 存储（`put/get`、sha256 元数据、
原子替换），接口形状与 S3 一致；验收不依赖任何外部服务或网络。

## 目录

```
include/writeamp.h          # 计数与块帧 API（保留 wa_init/wa_add/wa_amp 旧接口）
src/writeamp.c              # 计数、比值、块帧模型与 wa_frame_write 实现
tests/test_writeamp.c       # 题面八条验收项的严格测试（退出码即判负）
acceptance/                 # 计时/盘测探针与 run_acceptance.sh
server/wa_core.py           # ctypes 绑定 build/libwriteamp.so（口径同源）
server/wa_server.py         # HTTP 服务 + SQLite 统计表 + 本地对象存储 + 写入路径
server/web/index.html       # 单文件前端面板（原生 JS/SVG，无 CDN 依赖）
server/verify_e2e.py        # 全链路验收并写 record_6
artifacts/acceptance/       # 实测记录与截图（验收证据）
```

`make run` 会构建并运行仓库里全部 20 个组件的测试；其余 19 个组件保留
任务基线中的运行时缺陷，不属于本次 writeamp 任务范围。writeamp 的权威
验收入口是 `make acceptance` 与 `make test-writeamp`。
