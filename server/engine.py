"""engine —— 服务端写入路径上的空间回收编排。

写入路径：PUT /api/objects/<key> -> 按数据长度分配连续块（C 核心 first-fit）
-> 数据落到块卷 volume.bin 的对应块偏移。
回收路径：删除/覆盖对象或显式回收区间 -> C 核心按连续段合并计数
-> 生成回收结果清单 -> 写 SQLite reclaim_records 回收表
-> 清单写入对象存储 -> 记录回写对象坐标。
所有 C 调用与持久化都在同一把 RLock 下串行（C 核心本身非线程安全）。
"""
from __future__ import annotations

import math
import threading
import uuid
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from .config import ServerConfig
from .db import Database, utc_now_iso
from .fragcore import FragGrid
from .objstore import ObjectStore, make_object_store, manifest_bytes

RESULT_BUCKET = "reclaim-results"
MANIFEST_SCHEMA = "frag-reclaim-result/v1"
RUNS_IN_MANIFEST_LIMIT = 2000


class NoSpaceError(RuntimeError):
    pass


class ObjectNotFoundError(RuntimeError):
    pass


class BlockVolume:
    """块设备镜像：每个块 block_bytes 字节，对象数据按 start_block 偏移落盘。"""

    def __init__(self, path: str | Path, blocks: int, block_bytes: int):
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.block_bytes = block_bytes
        self.total_size = blocks * block_bytes
        if self.path.exists() and self.path.stat().st_size == self.total_size:
            self.f = self.path.open("r+b")
        else:
            self.f = self.path.open("w+b")
            self.f.truncate(self.total_size)

    def write_bytes(self, start_block: int, data: bytes) -> None:
        offset = start_block * self.block_bytes
        self.f.seek(offset)
        written = self.f.write(data)
        if written != len(data):
            raise OSError("块卷写入长度不足")
        self.f.flush()

    def read_bytes(self, start_block: int, length: int) -> bytes:
        self.f.seek(start_block * self.block_bytes)
        return self.f.read(length)

    def zero_blocks(self, start_block: int, nblocks: int) -> None:
        self.f.seek(start_block * self.block_bytes)
        self.f.write(b"\0" * (nblocks * self.block_bytes))
        self.f.flush()

    def close(self) -> None:
        self.f.close()


class Engine:
    def __init__(self, cfg: ServerConfig):
        self.cfg = cfg
        self.lock = threading.RLock()
        # 新卷初始全部空闲：N 块构成一个大段（与 trim_init 的 0=空闲约定一致）。
        self.grid = FragGrid(cfg.blocks, all_free=True)
        self.db = Database(cfg.db_path)
        self.store: ObjectStore = make_object_store(cfg)
        self.volume = BlockVolume(cfg.volume_path, cfg.blocks, cfg.block_bytes)

    def close(self) -> None:
        with self.lock:
            self.volume.close()
            self.db.close()
            self.grid.close()

    # ---------------- 计数快照 ----------------
    @staticmethod
    def _counters(g: FragGrid) -> dict[str, Any]:
        blocks = g.blocks()
        free = g.free_blocks()
        segs = g.segments()
        return {
            "blocks": blocks,
            "used_blocks": blocks - free,
            "free_blocks": free,
            "segments": segs,
            "largest_run": g.largest_run(),
            "fragmentation_rate": (segs / blocks) if blocks else 0.0,
            "run_density": (segs / free) if free else 0.0,
            "reclaim_calls": g.reclaim_calls(),
        }

    def stats(self, include_runs: bool = True) -> dict[str, Any]:
        with self.lock:
            snap = self._counters(self.grid)
            snap["block_bytes"] = self.cfg.block_bytes
            snap["fragmentation_pct"] = round(snap["fragmentation_rate"] * 100.0, 4)
            snap["severity"] = self._severity(snap["fragmentation_rate"])
            if include_runs:
                snap["runs"] = [
                    {"start": s, "length": ln} for s, ln in self.grid.runs()
                ]
            return snap

    @staticmethod
    def _severity(rate: float) -> str:
        if rate < 0.20:
            return "ok"
        if rate < 0.50:
            return "warn"
        return "severe"

    def health(self) -> dict[str, Any]:
        with self.lock:
            return {
                "ok": True,
                "blocks": self.cfg.blocks,
                "block_bytes": self.cfg.block_bytes,
                "objstore_backend": type(self.store).__name__,
                "reclaim_records": self.db.reclaim_count(),
            }

    # ---------------- 回收记录 -> DB + 对象存储 ----------------
    def _persist_record(self, *, source: str, from_block: int, block_count: int,
                        newly: int, before: dict[str, Any], after: dict[str, Any],
                        object_key: str | None = None, note: str | None = None,
                        detail: dict[str, Any] | None = None,
                        runs_after: list[tuple[int, int]] | None = None) -> dict[str, Any]:
        reclaim_id = "rec-" + uuid.uuid4().hex[:16]
        now = utc_now_iso()
        day = datetime.now(timezone.utc).strftime("%Y/%m/%d")
        result_key = f"{day}/{reclaim_id}.json"

        manifest: dict[str, Any] = {
            "schema": MANIFEST_SCHEMA,
            "reclaim_id": reclaim_id,
            "created_at": now,
            "source": source,
            "object_key": object_key,
            "request": {"from_block": from_block, "block_count": block_count},
            "accounting": {
                "new_free_blocks": newly,
                "free_before": before["free_blocks"],
                "free_after": after["free_blocks"],
                "marked_equals_freed_delta":
                    after["free_blocks"] - before["free_blocks"] == newly,
            },
            "segmentation": {
                "metric": "segments_per_blocks",
                "segments_before": before["segments"],
                "segments_after": after["segments"],
                "largest_after": after["largest_run"],
                "fragmentation_before": before["fragmentation_rate"],
                "fragmentation_after": after["fragmentation_rate"],
                "run_density_after": after["run_density"],
            },
        }
        if runs_after is not None:
            manifest["runs_after"] = [
                {"start": s, "length": ln} for s, ln in runs_after[:RUNS_IN_MANIFEST_LIMIT]
            ]
            manifest["runs_truncated"] = len(runs_after) > RUNS_IN_MANIFEST_LIMIT
        if detail:
            manifest["detail"] = detail

        data = manifest_bytes(manifest)
        put = self.store.put(RESULT_BUCKET, result_key, data,
                             content_type="application/json")

        row = {
            "reclaim_id": reclaim_id,
            "source": source,
            "object_key": object_key,
            "from_block": from_block,
            "block_count": block_count,
            "new_free_blocks": newly,
            "free_before": before["free_blocks"],
            "free_after": after["free_blocks"],
            "segments_before": before["segments"],
            "segments_after": after["segments"],
            "largest_after": after["largest_run"],
            "frag_before": before["fragmentation_rate"],
            "frag_after": after["fragmentation_rate"],
            "metric": "segments_per_blocks",
            "result_bucket": put.bucket,
            "result_key": put.key,
            "result_uri": put.uri,
            "result_sha256": put.sha256,
            "manifest_json": manifest,
            "note": note,
            "created_at": now,
        }
        db_id = self.db.insert_reclaim(row)
        row["id"] = db_id
        row["manifest"] = manifest
        return row

    def reclaim_range(self, start: int, length: int, *, source: str = "direct",
                      object_key: str | None = None, note: str | None = None) -> dict[str, Any]:
        """对主网格执行一次回收并落库/落对象存储。"""
        if start < 0 or length <= 0 or start + length > self.cfg.blocks:
            raise ValueError(f"回收区间越界: [{start},{start + length}) / N={self.cfg.blocks}")
        with self.lock:
            before = self._counters(self.grid)
            newly = self.grid.reclaim(start, length)
            if newly < 0:
                raise ValueError("C 核心拒绝回收区间")
            after = self._counters(self.grid)
            runs = self.grid.runs()
            return self._persist_record(
                source=source, from_block=start, block_count=length, newly=newly,
                before=before, after=after, object_key=object_key, note=note,
                runs_after=runs,
            )

    # ---------------- 写入路径 ----------------
    def write_object(self, key: str, data: bytes) -> dict[str, Any]:
        if not isinstance(key, str) or not key or "/" in key or key in (".", ".."):
            raise ValueError("对象 key 非法（不允许含 '/' 的扁平 key）")
        if not isinstance(data, (bytes, bytearray)):
            raise ValueError("data 必须是 bytes")
        data = bytes(data)
        bs = self.cfg.block_bytes
        nblocks = max(1, math.ceil(len(data) / bs))
        if nblocks > self.cfg.blocks:
            raise NoSpaceError(f"对象需要 {nblocks} 块，超过卷容量 {self.cfg.blocks}")
        with self.lock:
            old = self.db.get_object(key)
            if old and old["state"] == "live":
                # 覆盖写：先在写入路径上回收旧对象的连续块（同样落回收表/对象存储）。
                self.reclaim_range(
                    old["start_block"], old["block_count"],
                    source="write-overwrite", object_key=key,
                    note=f"覆盖写回收旧对象 {key}",
                )
            start = self.grid.alloc_contig(nblocks)
            if start < 0:
                raise NoSpaceError(f"没有 {nblocks} 个连续空闲块容纳对象 {key!r}")
            self.volume.write_bytes(start, data)
            obj = {
                "key": key, "size_bytes": len(data),
                "block_count": nblocks, "start_block": start,
            }
            self.db.upsert_object(obj)
            return {**obj, "state": "live", "block_bytes": bs}

    def delete_object(self, key: str) -> dict[str, Any]:
        with self.lock:
            obj = self.db.get_object(key)
            if not obj or obj["state"] != "live":
                raise ObjectNotFoundError(f"对象不存在或已删除: {key}")
            rec = self.reclaim_range(
                obj["start_block"], obj["block_count"],
                source="write", object_key=key,
                note=f"删除对象 {key}，回收 {obj['block_count']} 个连续块",
            )
            try:
                self.volume.zero_blocks(obj["start_block"], obj["block_count"])
            except OSError:
                pass
            self.db.mark_object_deleted(key)
            return {"object": obj, "reclaim": rec}

    def list_objects(self) -> list[dict[str, Any]]:
        return self.db.list_objects()

    # ---------------- 查询回收记录 ----------------
    def list_reclaims(self, limit: int = 50, offset: int = 0) -> dict[str, Any]:
        records, total = self.db.list_reclaims(limit, offset)
        for r in records:
            r.pop("manifest_json", None)
        return {"records": records, "total": total, "limit": limit, "offset": offset}

    def get_reclaim(self, reclaim_id: str, with_manifest: bool = True) -> dict[str, Any] | None:
        rec = self.db.get_reclaim(reclaim_id)
        if not rec:
            return None
        if with_manifest and rec.get("result_bucket") and rec.get("result_key"):
            try:
                raw = self.store.get(rec["result_bucket"], rec["result_key"])
                import json
                rec["object_manifest"] = json.loads(raw.decode("utf-8"))
            except Exception as e:  # 对象存储读取失败不应拖垮记录查询
                rec["object_manifest_error"] = str(e)
        mj = rec.pop("manifest_json", None)
        if with_manifest and mj and "object_manifest" not in rec:
            import json
            rec["manifest"] = json.loads(mj)
        return rec

    def fetch_result_manifest(self, reclaim_id: str) -> dict[str, Any] | None:
        rec = self.db.get_reclaim(reclaim_id)
        if not rec or not rec.get("result_bucket"):
            return None
        import json
        raw = self.store.get(rec["result_bucket"], rec["result_key"])
        return json.loads(raw.decode("utf-8"))

    # ---------------- 题面/压测场景演练（独立 scratch 网格，不动主卷） ----------------
    def scenario_trim8(self) -> dict[str, Any]:
        """复现“8 个连块被报成 8 段 vs 正确 1 段”，并对比 8 个分散块=8 段。"""
        with self.lock:
            connected = FragGrid(32, all_free=False)
            try:
                before_c = self._counters(connected)
                newly_c = connected.reclaim(4, 8)
                after_c = self._counters(connected)
                runs_c = connected.runs()
                oracle_c = connected.scan_segments()
            finally:
                connected.close()

            scattered = FragGrid(32, all_free=False)
            try:
                before_s = self._counters(scattered)
                for k in range(8):
                    scattered.reclaim(k * 4, 1)  # 下标 0,4,...,28 互不相邻
                after_s = self._counters(scattered)
                runs_s = scattered.runs()
                oracle_s = scattered.scan_segments()
            finally:
                scattered.close()

            # 旧实现 trim_run 的口径：每个空闲块计一段 -> 段数==空闲块数。
            connected_buggy_segments = after_c["free_blocks"]
            scattered_buggy_segments = after_s["free_blocks"]

            detail = {
                "title": "8 个连续空闲块必须合并为 1 段；8 个分散空闲块才是 8 段",
                "connected": {
                    "setup": "N=32，全部占用后回收 [4,12)",
                    "requested_blocks": 8,
                    "new_free_blocks": newly_c,
                    "correct_segments": after_c["segments"],
                    "oracle_segments": oracle_c,
                    "buggy_segments_per_block": connected_buggy_segments,
                    "correct_fragmentation_pct": round(after_c["fragmentation_rate"] * 100, 4),
                    "buggy_fragmentation_pct":
                        round(connected_buggy_segments / 32 * 100, 4),
                    "runs": [{"start": s, "length": ln} for s, ln in runs_c],
                },
                "scattered": {
                    "setup": "N=32，回收下标 0,4,8,...,28 各 1 块",
                    "correct_segments": after_s["segments"],
                    "oracle_segments": oracle_s,
                    "buggy_segments_per_block": scattered_buggy_segments,
                    "correct_fragmentation_pct": round(after_s["fragmentation_rate"] * 100, 4),
                    "runs": [{"start": s, "length": ln} for s, ln in runs_s],
                },
            }
            rec = self._persist_record(
                source="scenario", from_block=4, block_count=8, newly=newly_c,
                before=before_c, after=after_c,
                note="场景演练：8 连块应为 1 段（旧实现误报 8 段）",
                detail=detail, runs_after=runs_c,
            )
            return {"record_id": rec["reclaim_id"], "record": rec,
                    "connected": detail["connected"], "scattered": detail["scattered"]}

    def scenario_story(self) -> dict[str, Any]:
        """复现压测“误报九成、实际一成”：N=1e6，100000 个 9 连空闲+1 占用单元。"""
        n = 1_000_000
        with self.lock:
            g = FragGrid(n, all_free=False)
            try:
                before = self._counters(g)
                total_marked = 0
                for k in range(100_000):
                    ret = g.reclaim(k * 10, 9)
                    if ret < 0:
                        raise RuntimeError(f"story reclaim failed at k={k}")
                    total_marked += 9
                after = self._counters(g)
                oracle_seg = g.scan_segments()
                oracle_free = g.scan_free()
            finally:
                g.close()

            buggy_segments = after["free_blocks"]  # 旧逐块口径
            buggy_rate = buggy_segments / n
            correct_rate = after["segments"] / n
            detail = {
                "title": "压测格局：空闲 900000 块排成 100000 个长度 9 的连续段",
                "blocks": n,
                "free_blocks": after["free_blocks"],
                "oracle_free": oracle_free,
                "correct_segments": after["segments"],
                "oracle_segments": oracle_seg,
                "pattern": "每个 10 块单元 = 9 空闲 + 1 占用，共 100000 单元",
                "buggy": {
                    "counter": "每个空闲块计一段",
                    "reported_segments": buggy_segments,
                    "fragmentation_rate": buggy_rate,
                    "fragmentation_pct": round(buggy_rate * 100, 4),
                },
                "correct": {
                    "counter": "极大连续空闲 run 计数",
                    "segments": after["segments"],
                    "fragmentation_rate": correct_rate,
                    "fragmentation_pct": round(correct_rate * 100, 4),
                    "mean_run_length": after["free_blocks"] / after["segments"],
                },
                "invariants": {
                    "segments_le_blocks": after["segments"] <= n,
                    "free_equals_marked": after["free_blocks"] == total_marked == 900_000,
                    "oracle_matches": oracle_seg == after["segments"] and oracle_free == after["free_blocks"],
                },
            }
            rec = self._persist_record(
                source="story", from_block=0, block_count=total_marked,
                newly=after["free_blocks"] - before["free_blocks"],
                before=before, after=after,
                note="场景演练：旧口径碎片率 90%，合并段口径实际 10%",
                detail=detail,
            )
            return {"record_id": rec["reclaim_id"], "record": rec, "story": detail}
