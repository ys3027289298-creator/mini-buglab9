"""HTTP 端到端测试：启动真实 ThreadingHTTPServer（随机端口 + 临时目录），
验证前端静态资源、接口契约、写入/删除/回收/场景全链路，以及数据库文件与
对象存储中的回收结果。"""
from __future__ import annotations

import json
import sqlite3
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from server.app import create_server  # noqa: E402
from server.config import ServerConfig  # noqa: E402


def http_request(method: str, url: str, body=None, headers=None, raw: bytes | None = None):
    data = None
    h = dict(headers or {})
    if raw is not None:
        data = raw
    elif body is not None:
        data = json.dumps(body).encode("utf-8")
        h.setdefault("Content-Type", "application/json")
    req = urllib.request.Request(url, data=data, headers=h, method=method)
    try:
        with urllib.request.urlopen(req, timeout=15) as resp:
            return resp.status, resp.headers.get("Content-Type", ""), resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.headers.get("Content-Type", ""), e.read()


class ServerHarness:
    def __init__(self, blocks: int = 64, block_bytes: int = 16):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.db_path = root / "frag.db"
        self.obj_dir = root / "objstore"
        self.cfg = ServerConfig(
            host="127.0.0.1", port=0, blocks=blocks, block_bytes=block_bytes,
            db_path=str(self.db_path), objstore_dir=str(self.obj_dir),
            volume_path=str(root / "volume.bin"), quiet=True,
        )
        self.httpd = create_server(self.cfg)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def url(self, path: str) -> str:
        return f"http://127.0.0.1:{self.port}{path}"

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        self.httpd.engine.close()
        self.thread.join(timeout=5)
        self.tmp.cleanup()


class TestApiEndToEnd(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.h = ServerHarness(blocks=64, block_bytes=16)

    @classmethod
    def tearDownClass(cls):
        cls.h.close()

    def _json(self, method, path, body=None, raw=None, headers=None):
        status, ctype, payload = http_request(
            method, self.h.url(path), body=body, raw=raw, headers=headers)
        try:
            return status, ctype, json.loads(payload.decode("utf-8"))
        except Exception:
            return status, ctype, payload.decode("utf-8", "replace")

    # ---- 前端静态资源 ----
    def test_01_frontend_served(self):
        status, ctype, html = self._json("GET", "/")
        self.assertEqual(status, 200)
        self.assertIn("text/html", ctype)
        for marker in ("碎片监控", "statFragPct", "blockMap", "recordsBody",
                       "btnTrim8", "btnStory", "trim8Result", "storyResult",
                       "writeForm", "objectList"):
            self.assertIn(marker, html, f"index.html 缺少 {marker}")
        status, ctype, js = self._json("GET", "/app.js")
        self.assertEqual(status, 200)
        self.assertIn("javascript", ctype)
        self.assertIn("/api/scenario/story", js)
        self.assertIn("/api/fragmentation", js)
        status, ctype, css = self._json("GET", "/styles.css")
        self.assertEqual(status, 200)
        self.assertIn("text/css", ctype)

    # ---- 健康与碎片接口 ----
    def test_02_health_and_fragmentation(self):
        status, _, h = self._json("GET", "/api/health")
        self.assertEqual(status, 200)
        self.assertTrue(h["ok"])
        self.assertEqual(h["blocks"], 64)
        self.assertEqual(h["objstore_backend"], "LocalObjectStore")

        status, _, s = self._json("GET", "/api/fragmentation")
        self.assertEqual(status, 200)
        # 新卷全空闲：64 块构成 1 段。
        self.assertEqual(s["blocks"], 64)
        self.assertEqual(s["free_blocks"], 64)
        self.assertEqual(s["segments"], 1)
        self.assertAlmostEqual(s["fragmentation_rate"], 1 / 64, places=12)
        self.assertIn("runs", s)
        self.assertEqual(s["runs"], [{"start": 0, "length": 64}])

    # ---- 写入路径（PUT 原始字节）+ 删除回收 ----
    def test_03_write_put_and_delete(self):
        data = b"Z" * (16 * 6)  # 6 块
        status, _, r = self._json("PUT", "/api/objects/obj-put", raw=data,
                                  headers={"Content-Type": "application/octet-stream"})
        self.assertEqual(status, 201, r)
        self.assertEqual(r["object"]["block_count"], 6)
        self.assertEqual(r["object"]["start_block"], 0)

        status, _, objs = self._json("GET", "/api/objects")
        keys = [o["key"] for o in objs["objects"]]
        self.assertIn("obj-put", keys)

        # 写入后空闲 58 块、仍是一个尾段。
        _, _, s = self._json("GET", "/api/fragmentation")
        self.assertEqual((s["free_blocks"], s["segments"]), (58, 1))

        status, _, d = self._json("DELETE", "/api/objects/obj-put")
        self.assertEqual(status, 200, d)
        rec = d["reclaim"]
        self.assertEqual(rec["source"], "write")
        self.assertEqual(rec["new_free_blocks"], 6)
        self.assertEqual(rec["segments_after"], 1)

        # 删除后整盘恢复。
        _, _, s2 = self._json("GET", "/api/fragmentation")
        self.assertEqual((s2["free_blocks"], s2["segments"]), (64, 1))

        # 重复删除 -> 404。
        status, _, err = self._json("DELETE", "/api/objects/obj-put")
        self.assertEqual(status, 404)
        self.assertIn("不存在", err["error"])

    # ---- JSON 写入接口 + 显式回收 ----
    def test_04_write_json_and_direct_reclaim(self):
        status, _, r = self._json("POST", "/api/write",
                                  {"key": "json-obj", "data": "hello"})
        self.assertEqual(status, 201, r)
        status, _, rec = self._json("POST", "/api/reclaim",
                                    {"from": 0, "len": 1, "note": "api 显式回收"})
        self.assertEqual(status, 201, rec)
        self.assertIn("reclaim", rec)
        # 越界 -> 400。
        status, _, err = self._json("POST", "/api/reclaim", {"from": 60, "len": 10})
        self.assertEqual(status, 400)

    # ---- 题面场景经 HTTP 复现，并落表/对象存储 ----
    def test_05_scenario_trim8_over_http(self):
        status, _, d = self._json("POST", "/api/scenario/trim8")
        self.assertEqual(status, 201, d)
        self.assertEqual(d["connected"]["correct_segments"], 1)
        self.assertEqual(d["connected"]["buggy_segments_per_block"], 8)
        self.assertEqual(d["scattered"]["correct_segments"], 8)
        rid = d["record_id"]

        status, _, recs = self._json("GET", "/api/reclaims?limit=50")
        ids = [r["reclaim_id"] for r in recs["records"]]
        self.assertIn(rid, ids)
        row = next(r for r in recs["records"] if r["reclaim_id"] == rid)
        self.assertEqual(row["source"], "scenario")
        self.assertTrue(row["result_uri"].startswith("objstore://"))

        status, _, manifest = self._json("GET", f"/api/results/{rid}")
        self.assertEqual(status, 200)
        self.assertEqual(manifest["schema"], "frag-reclaim-result/v1")
        self.assertEqual(manifest["detail"]["connected"]["correct_segments"], 1)

        status, _, one = self._json("GET", f"/api/reclaims/{rid}")
        self.assertEqual(status, 200)
        self.assertIn("object_manifest", one)

    def test_06_scenario_story_over_http(self):
        status, _, d = self._json("POST", "/api/scenario/story")
        self.assertEqual(status, 201, d)
        st = d["story"]
        self.assertAlmostEqual(st["buggy"]["fragmentation_rate"], 0.90, places=9)
        self.assertAlmostEqual(st["correct"]["fragmentation_rate"], 0.10, places=9)
        self.assertEqual(st["correct_segments"], 100_000)
        rid = d["record_id"]
        status, _, manifest = self._json("GET", f"/api/results/{rid}")
        self.assertEqual(status, 200)
        self.assertTrue(manifest["detail"]["invariants"]["oracle_matches"])

    # ---- 未知接口 404 JSON；数据库文件确有回收表 ----
    def test_07_404_and_database_file(self):
        status, _, body = self._json("GET", "/api/nope")
        self.assertEqual(status, 404)
        self.assertIn("error", body)
        con = sqlite3.connect(self.h.cfg.db_path)
        count = con.execute("SELECT COUNT(*) FROM reclaim_records").fetchone()[0]
        self.assertGreaterEqual(count, 4)  # 03 删除 + 04 显式 + 05 + 06（03/04 各自还有写入？）
        tables = {r[0] for r in con.execute(
            "SELECT name FROM sqlite_master WHERE type='table'")}
        self.assertIn("reclaim_records", tables)
        con.close()
        # 对象存储目录里确实有回收结果 JSON。
        keys = list((self.h.obj_dir / "reclaim-results").rglob("*.json"))
        self.assertGreaterEqual(len(keys), 3)


if __name__ == "__main__":
    unittest.main(verbosity=2)
