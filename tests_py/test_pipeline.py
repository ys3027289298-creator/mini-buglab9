"""管线级集成测试：对象存储 + SQLite 回收表 + Engine 写入/回收编排 + C 核心口径。

不经过 HTTP，直接验证：
- 本地对象存储的桶/键语义与路径越界防护；
- 回收表写入/查询；
- 服务端写入路径（分配连续块落卷）与删除路径（回收 -> 记录 -> 对象清单）；
- 题面场景与九成/一成压测场景的精确数字与持久化。
"""
from __future__ import annotations

import json
import sqlite3
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from server.config import ServerConfig  # noqa: E402
from server.db import Database  # noqa: E402
from server.engine import Engine  # noqa: E402
from server.objstore import LocalObjectStore, ObjectStoreError  # noqa: E402


def make_cfg(tmp: Path, **over) -> ServerConfig:
    base = dict(
        host="127.0.0.1", port=0, blocks=32, block_bytes=16,
        db_path=str(tmp / "frag.db"),
        objstore_dir=str(tmp / "objstore"),
        volume_path=str(tmp / "volume.bin"),
        quiet=True,
    )
    base.update(over)
    return ServerConfig(**base)


class TestObjectStore(unittest.TestCase):
    def test_put_get_list_and_hash(self):
        with tempfile.TemporaryDirectory() as d:
            store = LocalObjectStore(d)
            payload = json.dumps({"a": 1}, ensure_ascii=False).encode()
            r = store.put("reclaim-results", "2026/12/10/rec-abc.json", payload)
            self.assertEqual(r.bucket, "reclaim-results")
            self.assertTrue(r.uri.startswith("objstore://reclaim-results/"))
            self.assertEqual(r.size, len(payload))
            self.assertEqual(r.sha256, __import__("hashlib").sha256(payload).hexdigest())
            self.assertTrue(store.exists("reclaim-results", "2026/12/10/rec-abc.json"))
            self.assertEqual(store.get("reclaim-results", "2026/12/10/rec-abc.json"), payload)
            keys = store.list_keys("reclaim-results")
            self.assertIn("2026/12/10/rec-abc.json", keys)

    def test_path_traversal_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            store = LocalObjectStore(d)
            for bad in ("../evil", "a/../../etc/passwd", "/etc/passwd", "bad bucket"):
                with self.assertRaises(ObjectStoreError):
                    if "/" in bad and not bad.startswith("/"):
                        store.put("b1", bad, b"x")
                    else:
                        store.put(bad, "k.json", b"x")


class TestDatabase(unittest.TestCase):
    def test_reclaim_table_schema_and_crud(self):
        with tempfile.TemporaryDirectory() as d:
            db = Database(Path(d) / "t.db")
            db.insert_reclaim({
                "reclaim_id": "rec-test1", "source": "direct", "from_block": 4,
                "block_count": 8, "new_free_blocks": 8,
                "free_before": 24, "free_after": 32,
                "segments_before": 0, "segments_after": 1,
                "largest_after": 8, "frag_before": 0.0, "frag_after": 1 / 32,
                "result_bucket": "reclaim-results", "result_key": "rec-test1.json",
            })
            rec = db.get_reclaim("rec-test1")
            self.assertIsNotNone(rec)
            self.assertEqual(rec["segments_after"], 1)
            self.assertEqual(db.reclaim_count(), 1)
            rows, total = db.list_reclaims(10, 0)
            self.assertEqual(total, 1)
            self.assertEqual(rows[0]["reclaim_id"], "rec-test1")
            db.close()
            # 直接用 sqlite3 验证回收表确实落在数据库文件里。
            con = sqlite3.connect(Path(d) / "t.db")
            cols = {r[1] for r in con.execute("PRAGMA table_info(reclaim_records)")}
            self.assertIn("reclaim_id", cols)
            self.assertIn("segments_after", cols)
            self.assertIn("result_uri", cols)
            self.assertEqual(con.execute("SELECT COUNT(*) FROM reclaim_records").fetchone()[0], 1)
            con.close()


class TestEngineWritePath(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.engine = Engine(make_cfg(self.tmp))

    def tearDown(self):
        self.engine.close()
        self._tmp.cleanup()

    def test_write_delete_creates_record_and_object_manifest(self):
        # 32 块 × 16B；写一个 8 块对象（128B）。
        obj = self.engine.write_object("alpha", b"A" * 128)
        self.assertEqual(obj["block_count"], 8)
        self.assertEqual(obj["start_block"], 0)
        # 数据确实按起始块偏移落到块卷。
        self.assertEqual(self.engine.volume.read_bytes(0, 8), b"A" * 8)
        snap = self.engine.stats()
        self.assertEqual(snap["free_blocks"], 24)
        self.assertEqual(snap["segments"], 1)  # 尾部 [8,32) 一个大段

        out = self.engine.delete_object("alpha")
        rec = out["reclaim"]
        self.assertEqual(rec["source"], "write")
        self.assertEqual(rec["new_free_blocks"], 8)
        self.assertEqual(rec["free_before"], 24)
        self.assertEqual(rec["free_after"], 32)
        self.assertEqual(rec["segments_before"], 1)
        self.assertEqual(rec["segments_after"], 1)  # 回收头部后与尾部连成整盘
        self.assertTrue(rec["result_uri"].startswith("objstore://reclaim-results/"))

        # 回收清单确实进了对象存储，且内容与记录口径一致。
        manifest = self.engine.fetch_result_manifest(rec["reclaim_id"])
        self.assertIsNotNone(manifest)
        self.assertEqual(manifest["accounting"]["free_after"], 32)
        self.assertTrue(manifest["accounting"]["marked_equals_freed_delta"])
        self.assertEqual(manifest["segmentation"]["segments_after"], 1)

        # 数据库回收表可查。
        fetched = self.engine.get_reclaim(rec["reclaim_id"])
        self.assertEqual(fetched["object_key"], "alpha")
        self.assertEqual(self.engine.db.reclaim_count(), 1)

    def test_middle_delete_creates_two_runs_then_merges(self):
        # 三个 8 块对象占满 [0,24)，尾部 [24,32) 空闲。
        self.engine.write_object("A", b"a" * 128)  # [0,8)
        self.engine.write_object("B", b"b" * 128)  # [8,16)
        self.engine.write_object("C", b"c" * 128)  # [16,24)
        self.assertEqual(self.engine.stats()["segments"], 1)  # [24,32)
        # 删除中间对象 B -> [8,16) 成为新段，与尾部 [24,32) 分散 => 2 段。
        self.engine.delete_object("B")
        s = self.engine.stats()
        self.assertEqual(s["free_blocks"], 16)
        self.assertEqual(s["segments"], 2)
        runs_map = {r["start"]: r["length"] for r in s["runs"]}
        self.assertEqual(runs_map[8], 8)
        self.assertEqual(runs_map[24], 8)
        # 再删 A：[0,8) 与 [8,16) 合并为 [0,16)，仍与 [24,32) 分开 => 2 段。
        self.engine.delete_object("A")
        s = self.engine.stats()
        self.assertEqual(s["segments"], 2)
        self.assertEqual(s["runs"][0], {"start": 0, "length": 16})
        # 删除 C 后整盘恢复为一个段。
        self.engine.delete_object("C")
        s = self.engine.stats()
        self.assertEqual((s["free_blocks"], s["segments"], s["largest_run"]), (32, 1, 32))
        # 每次删除都有回收记录与对象清单。
        self.assertEqual(self.engine.db.reclaim_count(), 3)
        listing = self.engine.list_reclaims(50, 0)
        self.assertEqual(listing["total"], 3)
        for r in listing["records"]:
            self.assertTrue(self.engine.store.exists(r["result_bucket"], r["result_key"]))

    def test_overwrite_reclaims_old_extent(self):
        self.engine.write_object("k", b"x" * 16)   # 1 块 @0
        self.engine.write_object("k", b"y" * 64)   # 覆盖：先回收 [0,1)，再分配 4 块 @0
        obj = self.engine.db.get_object("k")
        self.assertEqual(obj["block_count"], 4)
        records = self.engine.list_reclaims(50, 0)["records"]
        sources = [r["source"] for r in records]
        self.assertIn("write-overwrite", sources)

    def test_reclaim_range_delta_matches(self):
        rec = self.engine.reclaim_range(4, 8, source="direct", note="test")
        self.assertEqual(rec["new_free_blocks"], 0)  # 新卷 [4,12) 本就空闲
        self.assertEqual(rec["free_after"] - rec["free_before"], 0)
        # 越界拒绝。
        with self.assertRaises(ValueError):
            self.engine.reclaim_range(30, 10)
        self.assertEqual(self.engine.db.reclaim_count(), 1)


class TestScenarios(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.engine = Engine(make_cfg(self.tmp))

    def tearDown(self):
        self.engine.close()
        self._tmp.cleanup()

    def test_trim8_scenario_exact_numbers_and_persistence(self):
        out = self.engine.scenario_trim8()
        c, s = out["connected"], out["scattered"]
        self.assertEqual(c["correct_segments"], 1)
        self.assertEqual(c["oracle_segments"], 1)
        self.assertEqual(c["buggy_segments_per_block"], 8)
        self.assertEqual(c["runs"], [{"start": 4, "length": 8}])
        self.assertEqual(s["correct_segments"], 8)
        self.assertEqual(s["oracle_segments"], 8)
        self.assertEqual(len(s["runs"]), 8)
        # 记录与对象清单落盘。
        rid = out["record_id"]
        rec = self.engine.db.get_reclaim(rid)
        self.assertIsNotNone(rec)
        manifest = self.engine.fetch_result_manifest(rid)
        self.assertIn("detail", manifest)
        self.assertTrue(self.engine.store.exists(rec["result_bucket"], rec["result_key"]))

    def test_story_scenario_90_vs_10(self):
        out = self.engine.scenario_story()
        st = out["story"]
        self.assertEqual(st["blocks"], 1_000_000)
        self.assertEqual(st["free_blocks"], 900_000)
        self.assertEqual(st["correct_segments"], 100_000)
        self.assertEqual(st["oracle_segments"], 100_000)
        self.assertAlmostEqual(st["buggy"]["fragmentation_rate"], 0.90, places=12)
        self.assertAlmostEqual(st["correct"]["fragmentation_rate"], 0.10, places=12)
        self.assertTrue(all(st["invariants"].values()))
        rid = out["record_id"]
        self.assertIsNotNone(self.engine.db.get_reclaim(rid))
        manifest = self.engine.fetch_result_manifest(rid)
        self.assertEqual(manifest["detail"]["correct"]["segments"], 100_000)


if __name__ == "__main__":
    unittest.main(verbosity=2)
