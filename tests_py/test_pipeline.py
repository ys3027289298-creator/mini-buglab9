"""管线级测试：
  1) 直接通过 ctypes 调用 C 核心，用独立 Python 写集预言机跑 2000 事务对账；
  2) 对象存储本地后端 put/get/sha 与路径安全；
  3) TransactionService 在临时目录跑 N=500 压测，验证服务编排 + SQLite +
     对象存储全链路（不经 HTTP）。
"""
from __future__ import annotations

import hashlib
import json
import random
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from server.config import ServerConfig  # noqa: E402
from server.objstore import LocalObjectStore, ObjectStoreError  # noqa: E402
from server.service import TransactionService  # noqa: E402
from server.txncore import (  # noqa: E402
    TxnCore,
    VERDICT_CLEAN,
    VERDICT_SELF,
    VERDICT_CONFLICT,
)


class TestCTypesCoreOracle(unittest.TestCase):
    def test_four_rules_directly(self):
        with TxnCore() as c:
            v, peer = c.write(1, 100)
            self.assertEqual((v, peer), (VERDICT_CLEAN, 0))
            v, _ = c.write(1, 100)
            self.assertEqual(v, VERDICT_SELF, "R1")
            self.assertEqual(c.counts()["self_writes"], 1)

            v, peer = c.write(2, 100)
            self.assertEqual(v, VERDICT_CONFLICT)
            self.assertEqual(peer, 1, "R2 对手为首写者")
            self.assertTrue(c.pair_conflict(1, 2))
            self.assertTrue(c.relation_conflict(1))
            self.assertTrue(c.relation_conflict(2))

            c.write(3, 200)
            c.write(4, 201)
            self.assertFalse(c.pair_conflict(3, 4), "R3")
            self.assertFalse(c.pair_conflict(1, 3))

            self.assertEqual(c.commit(1), 0)
            self.assertEqual(c.status(1), 1)  # TE_TXN_COMMITTED
            v, peer = c.write(5, 100)
            self.assertEqual((v, peer), (VERDICT_CONFLICT, 1))
            self.assertEqual(c.status(1), 1, "R4 锚点仍为 committed")
            self.assertEqual(c.commit(2), 1, "冲突事务提交被拒")
            self.assertEqual(c.commit(5), 1)
            self.assertEqual(c.counts()["conflicts"], 2)

            events = c.conflicts()
            self.assertEqual([(e["newcomer"], e["peer"], e["key_id"])
                              for e in events],
                             [(2, 1, 100), (5, 1, 100)])

    def test_2000_txn_python_oracle_reconcile(self):
        rng = random.Random(99)
        n, kp = 2000, 500
        with TxnCore() as c:
            owner = [0] * (kp + 1)
            txn_keys = {}
            self_plays = 0
            for i in range(1, n + 1):
                k1 = rng.randrange(1, kp + 1)
                v, _ = c.write(i, k1)
                self.assertIn(v, (VERDICT_CLEAN, VERDICT_CONFLICT))
                keys = {k1}
                owner[k1] += 1
                if rng.randrange(100) < 30:
                    v, _ = c.write(i, k1)
                    self.assertEqual(v, VERDICT_SELF)
                    self_plays += 1
                if rng.randrange(2) == 0:
                    k2 = rng.randrange(1, kp + 1)
                    c.write(i, k2)
                    if k2 != k1:
                        keys.add(k2)
                        owner[k2] += 1
                    else:
                        self_plays += 1
                txn_keys[i] = keys

            expected_events = sum(w - 1 for w in owner if w >= 1)
            self.assertEqual(c.counts()["conflicts"], expected_events)
            self.assertEqual(c.counts()["self_writes"], self_plays)
            mismatches = 0
            for i, keys in txn_keys.items():
                oracle_rel = any(owner[k] >= 2 for k in keys)
                if bool(c.relation_conflict(i)) != oracle_rel:
                    mismatches += 1
            self.assertEqual(mismatches, 0, "Python 预言机逐事务对账")
            for e in c.conflicts():
                self.assertNotEqual(e["newcomer"], e["peer"])
                self.assertTrue(c.pair_conflict(e["newcomer"], e["peer"]))


class TestObjectStore(unittest.TestCase):
    def test_local_put_get_sha_and_safety(self):
        with tempfile.TemporaryDirectory() as tmp:
            store = LocalObjectStore(tmp)
            payload = json.dumps({"hello": "对象存储"}, ensure_ascii=False).encode()
            put = store.put("txn-commit-logs",
                            "commits/2026/12/10/txn-1-abc.json", payload)
            self.assertEqual(put.sha256,
                             hashlib.sha256(payload).hexdigest())
            self.assertEqual(store.get(put.bucket, put.key), payload)
            self.assertTrue(store.exists(put.bucket, put.key))
            keys = store.list_keys("txn-commit-logs")
            self.assertTrue(any(k.endswith("txn-1-abc.json") for k in keys))
            with self.assertRaises(ObjectStoreError):
                store.put("bad bucket!", "k.json", b"x")
            with self.assertRaises(ObjectStoreError):
                store.get("txn-commit-logs", "../../etc/passwd")


class TestServiceStressPipeline(unittest.TestCase):
    def test_service_stress_500_reconciles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cfg = ServerConfig(
                host="127.0.0.1", port=0,
                db_path=str(root / "svc.db"),
                objstore_dir=str(root / "obj"),
                quiet=True,
            )
            svc = TransactionService(cfg)
            try:
                report = svc.run_stress(n=500, seed=2026)
                self.assertTrue(report["reconciled"],
                                msg=json.dumps(report, ensure_ascii=False))
                self.assertEqual(report["relation_mismatches"], 0)
                self.assertEqual(report["conflict_events"],
                                 report["oracle_conflict_events"])
                self.assertEqual(report["db_conflict_rows"],
                                 report["oracle_conflict_events"])
                self.assertEqual(report["self_pair_conflicts"], 0)
                self.assertEqual(report["commit_logs_readback_bad"], 0)
                self.assertGreater(report["committed_txns"], 0)
                # 服务读模型可用
                txns = svc.list_txns(limit=500)
                self.assertEqual(len(txns), 500)
                self.assertGreater(len(svc.list_conflicts(limit=1000)), 0)
                self.assertGreater(len(svc.list_commit_logs(limit=1000)), 0)
                stats = svc.stats()
                self.assertGreater(stats["engine"]["writes"], 500)
            finally:
                svc.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
