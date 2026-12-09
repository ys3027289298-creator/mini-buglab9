# mini-buglab9

存储引擎与文件系统组件，缺陷在运行时暴露。

```
make run
```

## consread：一致性读（按版本读）

`consread` 组件的线上缺陷：`cr_get` 只按 `key` 匹配、完全不看 `ver`，
连续写过两个版本后按第 1 版读会拿到第 2 版的值，而每次调用都返回成功；
单版本时碰巧正确，压测里旧版本读取全部读成新版本。

修复后的契约（`include/consread.h` / `src/consread.c`）：

- 查找键是完整的 `(key, ver)`，版本值按值复制进不可变版本槽，
  旧版本不会被后续写入或缓冲复用改写；顺序写、乱序写结果一致。
- 键/版本不存在时 `cr_get` 返回 0 且不修改输出值。
- 规模：键表开址哈希（10000 键）；每键优先用“下标即版本号”的稠密直取数组
  （单键 100 万版本、随机读约 10ns/次，-O2），版本稀疏/跨度巨大时自动迁移
  到每键开址版本哈希。
- 架构落点：服务端读路径 `server/consread_server.c`（HTTP 按版本接口 +
  `web/` 前端）；版本记录落数据库版本表 `src/cr_version_table.c`
  （追加帧 + CRC32 + 重放）；版本文件进对象存储 `src/cr_object_store.c`
  （目录后端、临时文件 + rename 原子写）；组装层 `src/cr_repo.c`。

一键验收（八条标准：逐版本正确性、缺失语义、三版本、50ns 性能门、
100 万随机对账、版本 1..100 万档位、键 1..10000 档位、序/乱序一致，
另含 ASan/UBSan、TSan、分层持久化重启与 HTTP 冒烟）：

```
make accept-consread
# 或
bash tests/run_consread_accept.sh
```

日志写入 `artifacts/acceptance/consread_accept.log`；全部通过时脚本退出码为 0。
