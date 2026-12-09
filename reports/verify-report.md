# dcache 判据验收报告

- 生成时间：2026-12-10 00:57:52
- 仓库提交：`12e5f05`（工作区含本次 dcache 修复）
- 总体结果：**全部通过**（23/23 项检查）

## 判据 → 证据

| 判据 | 结果 | 实测 |
|---|---|---|
| C1 精确 LRU/缺陷回归/十二档/20万流 C 测试 test_dcache_lru | ✅ PASS | rc=0, marker=found |
| C2 原始冒烟用例 C 测试 test_dcache | ✅ PASS | rc=0, marker=found |
| C3 服务端路径解析层 C 测试 test_dpath | ✅ PASS | rc=0, marker=found |
| C7 容量 16..1,000,000 十二档压测命中率全部 >= 0.85 | ✅ PASS | 16:0.907 / 32:0.905 / 64:0.905 / 128:0.905 / 256:0.906 / 512:0.906 / 1024:0.905 / 4096:0.911 / 16384:0.922 / 65536:0.966 / 262144:0.992 / 1000000:0.998 |
| P5 查询单次 <= 25 ns（cap=16，9 轮 300 万次中位） | ✅ PASS | long_median=11.59ns batch_min=6.93ns |
| P6 加入单次 <= 20 ns（cap=16，含满表 LRU 淘汰路径） | ✅ PASS | add_evict median=18.56ns batch_min=11.74ns；add_existing median=11.35ns |
| P3 基准各容量档命中率 >= 0.85 | ✅ PASS | 16:0.907 / 32:0.906 / 64:0.904 / 128:0.906 / 256:0.907 / 512:0.907 / 1024:0.907 / 4096:0.915 / 16384:0.938 / 65536:0.983 / 262144:0.996 / 1000000:0.999 |
| P8b 连续 20 万加入规模基准已运行（cap=1M 不淘汰 / cap=4096 稳态淘汰） | ✅ PASS | cap1M 166.1ns/add(含缺页)；cap4096 74.2ns/add |
| B0 基线复现原始缺陷：满后固定覆盖最后一格导致新键丢失 | ✅ PASS | 原始版 f16..f19 可见 1/4；20 万流后最后 16 条仅剩 1/16；cap16 同负载命中率 0.9844（修复版同档 0.907） |
| E1 服务启动并通过 /api/health | ✅ PASS | port=45545 backend=sqlite rows=2048 tree_paths=2589 |
| E2 前端看板由服务端提供且包含命中次数表格 | ✅ PASS | html_bytes=20651 |
| E3 统计接口返回容量/条数/命中率/淘汰 | ✅ PASS | cap=2048 size=2048 hit_rate=0.8613 evict=2427 |
| E4 GET /api/dcache/entries 按接口返回每条命中次数 | ✅ PASS | rows=500 max_hits=249 |
| E5 API 新加条目立即查得到（判据 4 服务端闭环） | ✅ PASS | add={'name': '/api/check/1796835470', 'ino': 999001, 'inserted': True} lookup={'name': '/api/check/1796835470', 'hit': True, 'ino': 999001} |
| E6 目录项缓存用于服务端文件路径解析（dpath） | ✅ PASS | resolve={'path': '/srv/f/f000007.html', 'result': 'cache_hit', 'rc': 1, 'ino': 19} |
| E7 服务端 5000 次混合流量区间命中率 >= 0.85 | ✅ PASS | delta_lookups=4500 delta_hit_rate=0.8833 cumulative=0.8657 |
| E8 缓存表落数据库 dcache_entry（SQLite）且行数与缓存镜像一致 | ✅ PASS | table=True db_rows=2048 cache_size=2048 flushed=2048 |
| E9 数据库表保存每条命中次数（热路径 >0）且含 API 新键 | ✅ PASS | f000000.hit_count=251; uniq_row=(999001, 1) |
| E10 GET /api/dcache/db/rows 可读取数据库目录缓存表 | ✅ PASS | db_rows_api=1000 |
| E11 服务收到 SIGTERM 后优雅退出并执行最终落库 | ✅ PASS | exit=0（-15=SIGTERM 正常终止） |
| E11b 服务日志包含最终落库记录 | ✅ PASS | [server] final flush: 2048 rows |
| E12 重启后从 dcache_entry 暖启动恢复条目与历史命中次数 | ✅ PASS | warm-restored=2048 行；API 返回 500 条；f000000.hits=251 |
| E13 第二次服务实例优雅退出 | ✅ PASS | exit=0 |

## 延迟实测（O3 -march=x86-64-v3，固定核）

| 模式 | long 中位 ns | long 最小 ns | 短批次最小 ns | 预算 |
|---|---:|---:|---:|---:|
| lookup @ cap=16 | 11.59 | 9.92 | 6.93 | ≤25 |
| add_existing @ cap=16 | 11.35 | 10.46 | 7.06 | ≤20 |
| add_evict_lru @ cap=16 | 18.56 | 16.36 | 11.74 | ≤20 |
| lookup @ cap=256 | 17.50 | 11.85 | 9.09 | ≤25 |
| add_existing @ cap=256 | 12.46 | 11.32 | 7.78 | ≤20 |
| add_evict_lru @ cap=256 | 15.88 | 14.51 | 9.54 | ≤20 |

## 容量档位命中率 — C 验收测试（20 万混合操作/档，ASan-O0 语义一致）

| 容量 | 命中率 |  ≥0.85 |
|---:|---:|:---:|
| 16 | 0.9067 | ✅ |
| 32 | 0.9054 | ✅ |
| 64 | 0.9048 | ✅ |
| 128 | 0.9052 | ✅ |
| 256 | 0.9060 | ✅ |
| 512 | 0.9063 | ✅ |
| 1,024 | 0.9055 | ✅ |
| 4,096 | 0.9106 | ✅ |
| 16,384 | 0.9216 | ✅ |
| 65,536 | 0.9656 | ✅ |
| 262,144 | 0.9917 | ✅ |
| 1,000,000 | 0.9979 | ✅ |

## 容量档位命中率 — O3 基准（10 万混合操作/档）

| 容量 | 命中率 |  ≥0.85 |
|---:|---:|:---:|
| 16 | 0.9068 | ✅ |
| 32 | 0.9060 | ✅ |
| 64 | 0.9042 | ✅ |
| 128 | 0.9059 | ✅ |
| 256 | 0.9075 | ✅ |
| 512 | 0.9071 | ✅ |
| 1,024 | 0.9074 | ✅ |
| 4,096 | 0.9150 | ✅ |
| 16,384 | 0.9376 | ✅ |
| 65,536 | 0.9830 | ✅ |
| 262,144 | 0.9958 | ✅ |
| 1,000,000 | 0.9989 | ✅ |

## 原始缺陷版基线对照（git 12e5f05 原样代码）

- `BASELINE_SCENARIO hot_f0_f3_alive=4/4 middle_f8_f14_alive=7/7 f15_alive=0 untouched_f4_f7_alive=4/4 new_f16_f19_visible=1/4`
- `BASELINE_STRESS cap=16 ops=200000 lookups=180391 hits=177582 hit_rate=0.9844`
- `BASELINE_STREAM200K cap=16 last16_present=1/16 first_key_i0_present=1`

## 复现方式

```bash
make run          # 全部 22 个 C 测试（ASan/UBSan；writeamp 为另一组件的预置缺陷）
make bench         # O3 延迟/命中率/20 万流基准
bash scripts/verify.sh   # 本报告的一键全量验收（C+基准+基线+服务+DB+前端）
python3 -I server/dcache_server.py --port 18080   # 启动看板
```
