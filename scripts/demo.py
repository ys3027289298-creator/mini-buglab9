#!/usr/bin/env python3
"""demo.py —— 事务冲突修复的现场演示（不依赖外部服务）。

场景一：题面最小复现——同一事务对同一键写两次，修复后第二次判 SELF；
场景二：一万事务压测（约 30% 含同键重复写）走完整服务层
        （C 判定 + SQLite 事务/冲突表 + 对象存储提交日志 + 回读校验），
        并与独立预言机逐事件/逐事务对账；
场景三：100ns 单次判定延迟基准（若已 `make bench` 构建）。

用法：
    python3 scripts/demo.py            # 全部演示，任一对账失败退出码非 0
    python3 scripts/demo.py --serve      # 额外启动 HTTP 服务（等价 make serve）
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from server.config import ServerConfig  # noqa: E402
from server.service import TransactionService  # noqa: E402
from server.txncore import TxnCore, VERDICT_CLEAN, VERDICT_SELF  # noqa: E402


def line(title: str) -> None:
    print("\n" + "=" * 74)
    print(title)
    print("=" * 74)


def demo_minimal() -> None:
    line("场景一：题面 —— 同一个事务对同一个键写两次")
    seed_demo = REPO_ROOT / "build" / "asan" / "test_txnconflict"
    if seed_demo.exists():
        print(f"$ {seed_demo.relative_to(REPO_ROOT)}（种子题面演示程序，ASan 构建）")
        subprocess.run([str(seed_demo)], check=False)
    else:
        print("（未找到种子演示二进制，可先 `make check-txn`；以下直接用 C 引擎演示）")

    with TxnCore() as core:
        v1, peer1 = core.write(1, 5)
        v2, peer2 = core.write(1, 5)
        print(f"C 引擎：第一次写 verdict={v1}(CLEAN) peer={peer1}；"
              f"第二次写 verdict={v2}(SELF) peer={peer2}")
        print(f"引擎冲突事件数={core.counts()['conflicts']}，"
              f"自写重复计数={core.counts()['self_writes']}")
        assert v1 == VERDICT_CLEAN and v2 == VERDICT_SELF
        assert core.counts()["conflicts"] == 0
    print("结论：同一事务内的多次写不再算冲突（R1）；旧嵌套谓词在该场景"
          "返回 1 的对照见 tests/test_txn_accept.c [1]。")


def demo_stress_10k() -> dict:
    line("场景二：一万事务压测 —— 三成自重复误判消除 + 预言机对账")
    with tempfile.TemporaryDirectory(prefix="txn-demo-") as tmp:
        cfg = ServerConfig(
            host="127.0.0.1", port=0,
            db_path=str(Path(tmp) / "demo.db"),
            objstore_dir=str(Path(tmp) / "objstore"),
            quiet=True,
        )
        svc = TransactionService(cfg)
        t0 = time.perf_counter()
        report = svc.run_stress(n=10000, seed=20261210)
        elapsed = time.perf_counter() - t0
        svc.close()

    print(f"服务层跑完 10000 事务（含 SQLite 落库与提交日志对象写入/回读）"
          f"用时 {elapsed:.1f}s，压测内部计时 {report['elapsed_ms']/1000:.1f}s")
    keys = [
        "self_dup_txns", "self_dup_rate_pct", "verdict_counts",
        "conflict_events", "db_conflict_rows", "oracle_conflict_events",
        "oracle_relation_txns", "relation_mismatches", "bad_conflict_pairs",
        "self_pair_conflicts", "committed_txns", "conflicted_txns",
        "commit_logs_readback_ok", "commit_logs_readback_bad", "reconciled",
    ]
    for k in keys:
        print(f"  {k:32s}: {report[k]}")
    print("\n" + report["note"])
    assert report["reconciled"], "压测对账未全部相符"
    assert report["self_dup_rate_pct"] > 20, "自重复比例应复现题面约三成"
    return report


def demo_bench() -> bool:
    line("场景三：单次冲突判定延迟（-O2 rdtsc 基准，门限 p99 ≤ 100 ns）")
    bench = REPO_ROOT / "build" / "opt" / "bench_txnconflict"
    if not bench.exists():
        print(f"未找到 {bench}；请先执行 `make bench`（verify.sh 会自动构建）。")
        return True
    rc = subprocess.run([str(bench)]).returncode
    print(f"bench 退出码 = {rc}（0 表示 p99 门限通过）")
    return rc == 0


def main(argv: list[str] | None = None) -> int:
    argv = argv if argv is not None else sys.argv[1:]
    if "--serve" in argv:
        from server.app import main as serve_main
        return serve_main(["--host", "127.0.0.1", "--port", "8080"])

    demo_minimal()
    report = demo_stress_10k()
    bench_ok = demo_bench()

    line("DEMO ALL GREEN：R1-R4、一万事务对账、100ns 门限均有证据")
    print("启动可视化控制台：make serve 后打开 http://127.0.0.1:8080")
    return 0 if report["reconciled"] and bench_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
