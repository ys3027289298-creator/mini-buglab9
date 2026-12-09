"""HTTP 端到端测试：启动真实 ThreadingHTTPServer（随机端口 + 临时目录），
验证前端静态资源、接口契约、R1-R4 四条冲突判据、SQLite 事务/冲突表、
对象存储提交日志回读，以及万事务压测场景的预言机对账。"""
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


def http_request(method: str, url: str, body=None):
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=30) as resp:
            return resp.status, resp.headers.get("Content-Type", ""), resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.headers.get("Content-Type", ""), e.read()


class ServerHarness:
    def __init__(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.db_path = root / "txnserver.db"
        self.obj_dir = root / "objstore"
        self.cfg = ServerConfig(
            host="127.0.0.1", port=0,
            db_path=str(self.db_path),
            objstore_dir=str(self.obj_dir),
            quiet=True,
        )
        self.httpd = create_server(self.cfg)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(
            target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def url(self, path: str) -> str:
        return f"http://127.0.0.1:{self.port}{path}"

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        self.httpd.service.close()
        self.thread.join(timeout=5)
        self.tmp.cleanup()


class TestTxnApiEndToEnd(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.h = ServerHarness()

    @classmethod
    def tearDownClass(cls):
        cls.h.close()

    def _json(self, method, path, body=None):
        status, ctype, payload = http_request(
            method, self.h.url(path), body=body)
        try:
            return status, ctype, json.loads(payload.decode("utf-8"))
        except Exception:
            return status, ctype, payload.decode("utf-8", "replace")

    def _db(self) -> sqlite3.Connection:
        conn = sqlite3.connect(str(self.h.db_path))
        conn.row_factory = sqlite3.Row
        return conn

    # ---- 前端静态资源 ----
    def test_01_frontend_served(self):
        status, ctype, html = self._json("GET", "/")
        self.assertEqual(status, 200)
        self.assertIn("text/html", ctype)
        for marker in ("事务冲突检测控制台", "statsCards", "txnTableBody",
                       "conflictBody", "logBody", "stressBtn", "stressResult",
                       "writeForm", "btnNewTxn"):
            self.assertIn(marker, html, f"index.html 缺少 {marker}")
        status, ctype, js = self._json("GET", "/app.js")
        self.assertEqual(status, 200)
        self.assertIn("javascript", ctype)
        self.assertIn("/api/scenario/stress", js)
        self.assertIn("/api/txns", js)
        self.assertIn("/api/conflicts", js)
        status, ctype, css = self._json("GET", "/styles.css")
        self.assertEqual(status, 200)
        self.assertIn("text/css", ctype)

    # ---- 健康/统计 ----
    def test_02_health_and_stats(self):
        status, _, h = self._json("GET", "/api/health")
        self.assertEqual(status, 200)
        self.assertTrue(h["ok"])
        self.assertIn("txnengine", h["core"])
        self.assertEqual(h["objstore_backend"], "LocalObjectStore")
        self.assertEqual(h["latency_gate_ns"], 100.0)
        status, _, s = self._json("GET", "/api/stats")
        self.assertEqual(status, 200)
        for key in ("db", "engine", "statuses"):
            self.assertIn(key, s)

    # ---- R1：同事务同键两次写不算冲突，可提交，日志进对象存储 ----
    def test_03_self_repeat_no_conflict_and_commit_log(self):
        status, _, r = self._json("POST", "/api/txns",
                                  {"note": "self-repeat"})
        self.assertEqual(status, 201, r)
        t1 = r["txn"]["id"]

        status, _, w1 = self._json(
            "POST", f"/api/txns/{t1}/write",
            {"key": "api/self-only", "value": "v1"})
        self.assertEqual(status, 200, w1)
        self.assertEqual(w1["verdict"], "clean")

        status, _, w2 = self._json(
            "POST", f"/api/txns/{t1}/write",
            {"key": "api/self-only", "value": "v2"})
        self.assertEqual(status, 200, w2)
        self.assertEqual(w2["verdict"], "self",
                         "R1：同一事务第二次写同一键必须判 self 而非冲突")

        status, _, detail = self._json("GET", f"/api/txns/{t1}")
        self.assertEqual(status, 200)
        self.assertEqual(len(detail["writes"]), 2)
        self.assertEqual(detail["conflicts"], [])

        status, _, c = self._json("POST", f"/api/txns/{t1}/commit", {})
        self.assertEqual(status, 200, c)
        self.assertEqual(c["txn"]["status"], "committed")
        self.assertTrue(c["commit_log"]["uri"].startswith(
            "objstore://txn-commit-logs/commits/"))

        # 对象存储回读 + sha256 校验
        status, _, manifest = self._json("GET", f"/api/results/{t1}")
        self.assertEqual(status, 200, manifest)
        self.assertTrue(manifest["_readback"]["sha_match"])
        self.assertEqual(len(manifest["writes"]), 2)
        self.assertEqual(manifest["semantics"]["r1_same_txn_repeated_key_write"],
                         "not_conflict")

        # 数据库事务表 / 冲突表 / 日志表
        conn = self._db()
        try:
            row = conn.execute(
                "SELECT status FROM transactions WHERE id=?", (t1,)).fetchone()
            self.assertEqual(row["status"], "committed")
            self.assertEqual(
                conn.execute("SELECT COUNT(*) AS c FROM conflicts WHERE txn_id=?",
                             (t1,)).fetchone()["c"], 0,
                "R1：自重复不得落冲突记录")
            self.assertEqual(
                conn.execute("SELECT COUNT(*) AS c FROM commit_logs WHERE txn_id=?",
                             (t1,)).fetchone()["c"], 1)
        finally:
            conn.close()

        obj_files = list((self.h.obj_dir / "txn-commit-logs").rglob("*.json"))
        self.assertTrue(obj_files, "对象存储中应有提交日志文件")

    # ---- R2 + R4：两事务同键冲突；已提交事务与新事务冲突必须判出 ----
    def test_04_cross_txn_same_key_vs_committed(self):
        status, _, ra = self._json("POST", "/api/txns", {"note": "anchor"})
        self.assertEqual(status, 201)
        ta = ra["txn"]["id"]
        status, _, w = self._json(
            "POST", f"/api/txns/{ta}/write", {"key": "api/hot-key", "value": "a"})
        self.assertEqual(status, 200, w)
        self.assertEqual(w["verdict"], "clean")
        status, _, c = self._json("POST", f"/api/txns/{ta}/commit", {})
        self.assertEqual(status, 200, c)
        self.assertEqual(c["txn"]["status"], "committed")

        status, _, rb = self._json("POST", "/api/txns", {"note": "newcomer"})
        tb = rb["txn"]["id"]
        status, _, conflict = self._json(
            "POST", f"/api/txns/{tb}/write",
            {"key": "api/hot-key", "value": "b"})
        self.assertEqual(status, 409, conflict)
        self.assertEqual(conflict["verdict"], "conflict")
        self.assertEqual(conflict["txn_id"], tb)
        self.assertEqual(conflict["peer_txn_id"], ta,
                         "冲突对手必须是键的首个写者（已提交锚点）")
        self.assertEqual(conflict["peer_status"], "committed",
                         "R4：必须判出与已提交事务的冲突")
        self.assertIn("conflict_id", conflict)

        status, _, detail = self._json("GET", f"/api/txns/{tb}")
        self.assertEqual(detail["txn"]["status"], "conflict")
        self.assertEqual(len(detail["conflicts"]), 1)
        self.assertEqual(detail["conflicts"][0]["peer_txn_id"], ta)
        self.assertEqual(detail["writes"][0]["verdict"], "conflict")

        status, _, cc = self._json("POST", f"/api/txns/{tb}/commit", {})
        self.assertEqual(status, 409, cc)
        self.assertEqual(cc["error"], "conflict")

        conn = self._db()
        try:
            row = conn.execute(
                "SELECT status FROM transactions WHERE id=?", (tb,)).fetchone()
            self.assertEqual(row["status"], "conflict")
            row = conn.execute(
                "SELECT peer_txn_id, key_text, phase FROM conflicts "
                "WHERE txn_id=?", (tb,)).fetchone()
            self.assertEqual(row["peer_txn_id"], ta)
            self.assertEqual(row["key_text"], "api/hot-key")
            self.assertEqual(row["phase"], "write-path")
            self.assertIsNotNone(
                conn.execute("SELECT 1 FROM commit_logs WHERE txn_id=?",
                             (ta,)).fetchone(),
                "先提交的锚点应有对象存储提交日志")
        finally:
            conn.close()

    # ---- R3：不同键不冲突，两个事务都能提交 ----
    def test_05_different_keys_no_conflict(self):
        ids = []
        for key in ("api/other-a", "api/other-b"):
            status, _, r = self._json("POST", "/api/txns", {})
            self.assertEqual(status, 201, r)
            tid = r["txn"]["id"]
            ids.append(tid)
            status, _, w = self._json(
                "POST", f"/api/txns/{tid}/write", {"key": key, "value": "x"})
            self.assertEqual(status, 200, w)
            self.assertEqual(w["verdict"], "clean")
            status, _, c = self._json("POST", f"/api/txns/{tid}/commit", {})
            self.assertEqual(status, 200, c)
        for tid in ids:
            status, _, detail = self._json("GET", f"/api/txns/{tid}")
            self.assertEqual(detail["conflicts"], [])
            self.assertEqual(detail["txn"]["status"], "committed")

    # ---- 列表/过滤接口 ----
    def test_06_listing_endpoints(self):
        status, _, r = self._json("GET", "/api/txns?status=committed&limit=50")
        self.assertEqual(status, 200)
        self.assertTrue(all(t["status"] == "committed" for t in r["txns"]))
        self.assertGreaterEqual(len(r["txns"]), 3)

        status, _, r = self._json("GET", "/api/conflicts?limit=50")
        self.assertEqual(status, 200)
        self.assertTrue(any(c["key_text"] == "api/hot-key" for c in r["conflicts"]))

        status, _, r = self._json("GET", "/api/commit-logs?limit=50")
        self.assertEqual(status, 200)
        self.assertGreaterEqual(len(r["logs"]), 2)

        status, _, r = self._json("GET", "/api/keys?limit=100")
        self.assertEqual(status, 200)
        self.assertTrue(any(k["key_text"] == "api/hot-key" for k in r["keys"]))

    # ---- 压测场景：N=300 全链路 + 预言机对账必须全部相符 ----
    def test_07_stress_scenario_reconciles(self):
        status, _, r = self._json(
            "POST", "/api/scenario/stress", {"n": 300, "seed": 7})
        self.assertEqual(status, 200, r)
        self.assertEqual(r["n"], 300)
        self.assertTrue(r["reconciled"], msg=json.dumps(r, ensure_ascii=False))
        self.assertGreater(r["self_dup_txns"], 0)
        self.assertAlmostEqual(r["self_dup_rate_pct"],
                               100.0 * r["self_dup_txns"] / 300, places=1)
        self.assertEqual(r["relation_mismatches"], 0)
        self.assertEqual(r["bad_conflict_pairs"], 0)
        self.assertEqual(r["self_pair_conflicts"], 0)
        self.assertEqual(r["conflict_events"], r["oracle_conflict_events"])
        self.assertEqual(r["db_conflict_rows"], r["oracle_conflict_events"])
        self.assertEqual(r["verdict_counts"]["self"], r["self_dup_txns"])
        self.assertEqual(r["commit_logs_readback_bad"], 0)
        self.assertEqual(r["committed_txns"] + r["conflicted_txns"], 300)


if __name__ == "__main__":
    unittest.main(verbosity=2)
