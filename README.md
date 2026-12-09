# mini-buglab9

存储引擎与文件系统组件，缺陷在运行时暴露。

```
make run
```

## txnconflict：事务自己跟自己冲突（已修复）

现象：同一事务对同一键写两次，提交被判成冲突，压测中约三成事务失败，
失败都被记成并发冲突。根因是 `src/txnconflict.c` 的 `txn_conflict()`
只比键、不比事务，同一事务的两条同键记录互相命中。

修复与交付：

- `src/txnconflict.c`：冲突只在**不同事务**之间判定，同事务多次写同一键
  不算冲突；已提交事务的写记录保留，与新事务写同键仍判冲突。
- 新增 `src/txnengine.c` + `include/txnengine.h`：双哈希 O(1) 冲突判定，
  支撑 1 万事务 / 2 万键档位与单次 ≤100ns 门限；C 验收、档位扫描、
  基准与 Python 服务端（ctypes）共用同一实现。
- `server/`（HTTP 服务 + SQLite 事务/冲突表 + 对象存储提交日志）、
  `web/`（状态仪表盘）、`tests_py/`（11 项集成测试）。

一键验收（R1-R4、100ns、一万事务对账、N=1..10000 / K=1..20000 逐档、
服务端/数据库/接口/前端/对象存储全链路）：

```
bash scripts/verify.sh
```

启动前端仪表盘：

```
make serve        # http://127.0.0.1:8080
```

详见 `docs/ACCEPTANCE.md`（每条指标对应的证据与实测数字）。
