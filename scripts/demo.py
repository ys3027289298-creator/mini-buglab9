#!/usr/bin/env python3
"""demo.py —— 用修复后的 C 核心现场复现题面与压测数字（不启动服务）。

用法：
    python3 scripts/demo.py            # 功能叙事 + 八条条件的关键证据
    python3 scripts/demo.py --serve    # 额外启动 HTTP 服务（等价 make serve）
"""
from __future__ import annotations

import random
import sys
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from server.fragcore import FragGrid  # noqa: E402


def line(title: str) -> None:
    print("\n" + "=" * 72)
    print(title)
    print("=" * 72)


def demo_trim8() -> None:
    line("场景一：题面 —— 8 个回收出来的连续空闲块")
    g = FragGrid(32, all_free=False)  # 32 块全部占用起步
    try:
        newly = g.reclaim(4, 8)       # 回收 [4,12)：8 个连在一起的块
        print(f"回收区间 [4,12) 请求 8 块，实际新释放 {newly} 块")
        print(f"  旧实现口径（每块计一段）：{g.free_blocks()} 段  -> 碎片率 "
              f"{g.free_blocks() / 32 * 100:.2f}%  （误判严重）")
        print(f"  修复后 run 合并口径      ：{g.segments()} 段  -> 碎片率 "
              f"{g.fragmentation_rate() * 100:.2f}%  （连续块本就该是一段）")
        print(f"  段枚举：{g.runs()}  暴力扫描段数：{g.scan_segments()}")
        assert g.segments() == 1 and g.scan_segments() == 1
    finally:
        g.close()

    d = FragGrid(32, all_free=False)
    try:
        for k in range(8):
            d.reclaim(k * 4, 1)       # 0,4,...,28：8 个互不相邻的分散块
        print(f"\n对照：8 个分散单块（步长 4）")
        print(f"  正确段数 {d.segments()}（扫描 {d.scan_segments()}），段枚举 {d.runs()}")
        assert d.segments() == 8 and d.scan_segments() == 8
    finally:
        d.close()


def demo_story() -> None:
    line("场景二：压测 —— 误报九成 vs 实际一成（N=1,000,000）")
    n = 1_000_000
    g = FragGrid(n, all_free=False)
    t0 = time.perf_counter()
    try:
        for k in range(100_000):
            g.reclaim(k * 10, 9)      # 每 10 块 = 9 空闲 + 1 占用
        elapsed = time.perf_counter() - t0
        free, seg = g.free_blocks(), g.segments()
        oracle = g.scan_segments()
        buggy = free / n
        correct = seg / n
        print(f"100,000 次区间回收（C 核心增量维护）耗时 {elapsed:.3f}s")
        print(f"空闲总量 {free:,}（= 标记量 900,000），连续段 {seg:,}，最长段 {g.largest_run()}")
        print(f"  旧逐块口径：报 {free:,} 段 -> 碎片率 {buggy * 100:.1f}% （九成误判）")
        print(f"  修复 run 口径：报 {seg:,} 段 -> 碎片率 {correct * 100:.1f}% （实际一成）")
        print(f"  暴力全量扫描段数 {oracle:,}，与增量计数一致：{oracle == seg}")
        assert free == 900_000 and seg == 100_000 and oracle == 100_000
        assert seg <= n
    finally:
        g.close()


def demo_10k() -> None:
    line("条件六：一万次随机回收后，段数与实际逐项相符（N=4096）")
    rng = random.Random(20261210)
    n = 4096
    g = FragGrid(n, all_free=False)
    mismatches = 0
    try:
        for step in range(1, 10001):
            frm = rng.randrange(n)
            length = rng.randint(1, min(128, n - frm))
            g.reclaim(frm, length)
            if g.segments() != g.scan_segments() or g.free_blocks() != g.scan_free():
                mismatches += 1
                if mismatches <= 3:
                    print(f"  第 {step} 步不一致：cached seg={g.segments()} free={g.free_blocks()}")
        s = g
        print(f"完成 10000 次回收：free={s.free_blocks()} segments={s.segments()} "
              f"largest={s.largest_run()}，不一致步数={mismatches}")
        assert mismatches == 0
        assert s.segments() <= n and s.segments() <= s.free_blocks()
    finally:
        g.close()


def demo_sizes() -> None:
    line("条件七/八：块数 32 -> 1,000,000 各档；连续长度 1..32 全枚举")
    sizes = [32, 64, 128, 1024, 65536, 262144, 1_000_000]
    for n in sizes:
        g = FragGrid(n, all_free=False)
        try:
            g.reclaim(0, n)  # 整块连续空闲
            assert g.segments() == 1 and g.free_blocks() == n
            print(f"  N={n:>7,}：整块连续 -> 1 段（free={g.free_blocks():,}）")
        finally:
            g.close()
    g32 = FragGrid(32, all_free=False)
    try:
        for length in range(1, 33):
            g32.reset(all_free=False)
            g32.reclaim(0, length)
            assert g32.segments() == 1, length
        print("  N=32：连续空闲长度 1..32 每一档均恰好 1 段 ✓")
    finally:
        g32.close()
    print("\n  50ns 统计门限请运行：make bench（-O2 实测 frag_stats 中位约 2ns）")


def main() -> int:
    print("mini-buglab9 · trim/frag 碎片段统计修复演示")
    demo_trim8()
    demo_story()
    demo_10k()
    demo_sizes()
    line("演示结论")
    print("八条硬性条件均由 tests/test_frag.c（630 万+ 断言）与 tests_py/ 集成测试覆盖；")
    print("完整门禁：bash scripts/verify.sh 或 make acceptance")
    if "--serve" in sys.argv:
        from server.app import main as serve_main
        return serve_main(["--port", "8080"])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
