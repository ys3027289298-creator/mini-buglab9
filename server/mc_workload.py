"""
mc_workload.py — 服务端内存路径上的确定性工作负载。

与 C 测试 tests/mc_test_util.h 的节拍布局保持同一构造思想：
先把 N 块全部按单块句柄分配并写入按 id 派生的载荷图案、登记校验和，
再按“洞长 1..4 + 占用间隔 2..6”的节拍释放，得到约 40% 空闲、
几十~上千个碎洞的布局。所有分配/释放/校验都经过 libmemcompact.so。
"""
from __future__ import annotations

import random
from typing import Dict, List

from mc_client import McArena


def build_fragmented(arena: McArena, seed: int = 20261209) -> Dict:
    """在给定竞技场（应为全新）上构造碎片布局，返回布局计划与统计。

    节拍区间与 C 测试一致（洞长 1..4、占用间隔 2..6，空闲约四成），
    但每节拍的具体长度由 seed 驱动的 PRNG 决定，不同种子产生不同
    碎片形态，便于趋势图展示真实差异。
    """
    rng = random.Random(seed)
    n = arena.nblocks
    bb = arena.block_bytes

    # 1) 占满：N 个稠密单块句柄（id == 块号 + 1），写图案并登记校验和。
    for bid in range(1, n + 1):
        hid = arena.alloc(1)  # 构造阶段关闭自动整理也无妨：全空竞技场必成功
        if hid != bid:
            raise RuntimeError(f"构造布局时句柄 id 异常: 期望 {bid}, 得到 {hid}")
        if bb:
            pat = bytes(((bid * 31 + k * 7 + 1) & 0xFF) for k in range(bb))
            arena.write_payload(hid, pat)
            arena.store_checksum(hid)

    # 2) 按节拍挖洞：释放连续 id 段 = 连续洞。
    free_blocks = 0
    hole_count = 0
    largest_hole = 0
    pos = 0
    seg = 0
    while pos < n:
        hl = rng.randint(1, 4)    # 洞长 1..4
        ul = rng.randint(2, 6)    # 占用间隔 2..6
        hl = min(hl, n - pos)
        for j in range(hl):
            if not arena.free(pos + j + 1):
                raise RuntimeError(f"释放句柄 {pos + j + 1} 失败")
        free_blocks += hl
        hole_count += 1
        largest_hole = max(largest_hole, hl)
        pos += hl
        if pos >= n:
            break
        pos += min(ul, n - pos)
        seg += 1

    stats = arena.stats()
    return {
        "seed": seed,
        "nblocks": n,
        "block_bytes": bb,
        "free_blocks": free_blocks,
        "free_ratio": round(free_blocks / n, 4),
        "hole_count": hole_count,
        "largest_hole": largest_hole,
        "request": largest_hole + 1,
        "stats": stats,
    }


def run_fixed_stress(nblocks: int = 4096, rounds: int = 10000,
                     seed: int = 424242, auto_compact: bool = True,
                     big_prob_permille: int = 300) -> Dict:
    """
    一万次受控申请序列（与 C test_mc_stress fixed 阶段同分布）：
    70% 小申请 1..4（可落入碎洞），30% 大块 5..32（超过最大碎洞）；
    成功即释放以复原布局。auto_compact=True 即服务端托管策略。
    """
    rng = random.Random(seed)
    with McArena(nblocks=nblocks, block_bytes=0, auto_compact=auto_compact) as a:
        plan = build_fragmented(a, seed=seed)
        failures = 0
        frag_fail = 0
        space_fail = 0
        free_sum_at_fail = 0
        for _ in range(rounds):
            if rng.randrange(1000) < big_prob_permille:
                n = rng.randint(5, 32)
            else:
                n = rng.randint(1, 4)
            st = a.stats()
            free_before = st["free_blocks"]
            hid = a.alloc(n)
            if hid:
                a.free(hid)
            else:
                failures += 1
                free_sum_at_fail += free_before
                if free_before >= n:
                    frag_fail += 1
                else:
                    space_fail += 1
        final = a.stats()
        verify = a.verify()
    return {
        "rounds": rounds,
        "nblocks": nblocks,
        "policy": "auto-compact" if auto_compact else "raw-first-fit",
        "failures": failures,
        "failure_rate": round(failures / rounds, 6),
        "frag_failures": frag_fail,
        "space_failures": space_fail,
        "avg_free_at_fail": round(free_sum_at_fail / failures, 1) if failures else 0.0,
        "avg_free_ratio_at_fail": round(
            (free_sum_at_fail / failures / nblocks), 4) if failures else 0.0,
        "compactions": final["compaction_count"],
        "initial_layout": {k: plan[k] for k in
                           ("free_blocks", "free_ratio", "hole_count", "largest_hole")},
        "verify_ok": verify["ok"],
    }


def rle_from_bitmap(bitmap: bytes) -> List[List[int]]:
    """把每块 1 字节的占用位图压缩成 [start, length, used] 游程。"""
    runs: List[List[int]] = []
    if not bitmap:
        return runs
    start = 0
    prev = bitmap[0]
    for i, v in enumerate(bitmap[1:], 1):
        if v != prev:
            runs.append([start, i - start, int(prev)])
            start = i
            prev = v
    runs.append([start, len(bitmap) - start, int(prev)])
    return runs
