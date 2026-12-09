# mini-buglab9

存储引擎与文件系统组件集合，缺陷在运行时暴露。本仓库在原有 20 个 C 组件之外，
针对“空间回收把连续空闲块误报成多段、碎片率虚高（九成 vs 实际一成）”的问题，
交付了修复后的段统计核心、八条硬性验收、服务端写入路径、SQLite 回收表、
HTTP 接口与前端仪表盘、对象存储结果落盘和端到端测试。详见
[`docs/ACCEPTANCE.md`](docs/ACCEPTANCE.md)。

## 快速开始

```bash
bash scripts/verify.sh     # 全量验收：C 630 万+ 断言 + 50ns 基准 + 16 个 Python 集成测试 + 演示
make serve                 # 启动服务与前端：http://127.0.0.1:8080
python3 scripts/demo.py    # 命令行复现 8 连块=1 段、九成/一成压测数字
```

仅运行原有 C 组件测试：

```bash
make run                   # ASan/UBSan 构建并运行 tests/test_*.c
```

## 目录

- `src/trim.c` + `include/trim.h` —— 题面组件：连续空闲块合并成段（本次修复点）。
- `src/frag.c` + `include/frag.h` —— 可伸缩（32..1,000,000 块）增量段统计核心，O(1) 统计。
- `tests/test_frag.c` —— 八条条件的综合验收（返回非零即失败）。
- `tests/bench_frag.c` —— 50ns 统计延迟门限（`make bench`，-O2）。
- `server/` —— Python 标准库服务：ctypes 绑定、HTTP API、SQLite 回收表、块卷、对象存储。
- `web/` —— 原生 HTML/CSS/JS 碎片监控仪表盘。
- `tests_py/` —— 管线与 HTTP 端到端测试（`make integration`）。
- `scripts/verify.sh`、`scripts/demo.py` —— 一键验收与叙事演示。
