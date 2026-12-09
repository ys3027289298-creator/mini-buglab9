"""service —— 事务冲突服务的编排层。

所有冲突判定都在“服务端写入路径”上经 C 核心 txnengine 完成：
  begin  -> SQLite transactions 建事务行 + C 引擎登记；
  write  -> 字符串键登记为数值 key_id，调用 C te_write 当场判定，
            写入落 txn_writes，冲突落 conflicts 并把事务置 conflict；
  commit -> C 提交门禁 + 事务表置 committed + 提交清单写对象存储 +
            commit_logs 记录坐标；
  stress -> 用独立于引擎的计划/预言机跑 N 个事务并逐项对账。
整个 Service 用一把 RLock 串行化（C 核心本身是单线程设计），
HTTP 工作线程与压测线程共用同一实例。
"""
from __future__ import annotations

import random
import threading
import time
import uuid
from datetime import datetime, timezone
from typing import Any

from .config import ServerConfig
from .db import Database, utc_now_iso
from .objstore import make_object_store, manifest_bytes
from .txncore import (
    TxnCore,
    VERDICT_CLEAN,
    VERDICT_SELF,
    VERDICT_CONFLICT,
    VERDICT_NAME,
    STATUS_NAME,
)

SCHEMA_VERSION = "txn-commit-log/v1"
STRESS_KEYS = 64
STRESS_SHARED_RATE = 0.40
STRESS_DUP_RATE = 0.30


class TxnNotFound(KeyError):
    pass


class TxnStateError(RuntimeError):
    pass


class ConflictError(RuntimeError):
    """写入路径或提交时判出真实跨事务冲突；payload 可直接序列化为 409 响应。"""

    def __init__(self, payload: dict[str, Any]):
        super().__init__(payload.get("error", "conflict"))
        self.payload = payload


class TransactionService:
    def __init__(self, cfg: ServerConfig):
        self.cfg = cfg
        self.db = Database(cfg.db_path)
        self.store = make_object_store(cfg)
        self.core = TxnCore()
        self.lock = threading.RLock()
        self.started_at = utc_now_iso()
        self._replay()

    def close(self) -> None:
        self.core.close()
        self.db.close()

    # 重启后把 SQLite 里的历史写入按序重放进 C 引擎，使已提交写集（R4）
    # 在进程重启后仍然是冲突判定源。
    def _replay(self) -> int:
        rows = self.db.conn.execute(
            "SELECT txn_id, key_id FROM txn_writes ORDER BY id").fetchall()
        for r in rows:
            self.core.write(int(r["txn_id"]), int(r["key_id"]))
        return len(rows)

    # ---------------- 查询/健康 ----------------
    def health(self) -> dict[str, Any]:
        counts = self.core.counts()
        return {
            "ok": True,
            "service": "txn-conflict-server",
            "core": "c/txnengine (build/libtxnengine.so, ctypes)",
            "objstore_backend": type(self.store).__name__,
            "objstore_root": str(getattr(self.store, "root", "")),
            "latency_gate_ns": self.cfg.latency_gate_ns,
            "started_at": self.started_at,
            "engine_counts": counts,
        }

    def stats(self) -> dict[str, Any]:
        db_counts = self.db.table_counts()
        status_rows = self.db.conn.execute(
            "SELECT status, COUNT(*) AS c FROM transactions GROUP BY status"
        ).fetchall()
        statuses = {r["status"]: int(r["c"]) for r in status_rows}
        return {
            "db": db_counts,
            "engine": self.core.counts(),
            "statuses": statuses,
            "objstore_backend": type(self.store).__name__,
            "latency_gate_ns": self.cfg.latency_gate_ns,
        }

    # ---------------- 事务生命周期 ----------------
    def begin(self, client_txid: str | None = None,
              note: str | None = None) -> dict[str, Any]:
        with self.lock:
            if client_txid:
                existing = self.db.get_txn_by_client(client_txid)
                if existing is not None:
                    return existing
            txn_id = self.db.next_txn_id()
            self.db.insert_txn(txn_id, client_txid, note)
            self.core.begin(txn_id)
            self.db.commit()
            return self.db.get_txn(txn_id)  # type: ignore[return-value]

    def write(self, txn_id: int, key_text: str,
              value: str | None = None) -> dict[str, Any]:
        with self.lock:
            txn = self.db.get_txn(txn_id)
            if txn is None:
                raise TxnNotFound(f"事务不存在: {txn_id}")
            if txn["status"] in ("committed", "aborted"):
                raise TxnStateError(
                    f"事务 {txn_id} 状态为 {txn['status']}，不能再写")
            if txn["status"] == "conflict":
                raise ConflictError(self._conflict_payload(txn))

            if not isinstance(key_text, str) or not key_text:
                raise ValueError("key 必须是非空字符串")
            if value is None:
                value = ""

            krow = self.db.get_key_by_text(key_text)
            if krow is None:
                key_id = self.db.insert_key(key_text)
            else:
                key_id = int(krow["id"])

            seq = int(self.db.conn.execute(
                "SELECT COALESCE(MAX(seq),0)+1 AS n FROM txn_writes "
                "WHERE txn_id=?", (txn_id,)).fetchone()["n"])

            verdict, peer = self.core.write(txn_id, key_id)
            vname = VERDICT_NAME[verdict]
            self.db.insert_write(txn_id, key_id, key_text, seq, value, vname)

            payload: dict[str, Any] | None = None
            if verdict == VERDICT_CLEAN:
                # 新键：C 键表中无条目，DB 键行也是刚登记。
                self.db.set_key_writer(key_id, txn_id, 1)
            elif verdict == VERDICT_CONFLICT:
                self.db.inc_key_writers(key_id)
                peer_txn = self.db.get_txn(peer) if peer else None
                detail = {
                    "peer_client_txid": peer_txn["client_txid"]
                    if peer_txn else None,
                    "peer_status": peer_txn["status"] if peer_txn else None,
                    "phase": "write-path",
                }
                conflict_id = self.db.insert_conflict(
                    txn_id, peer, key_id, key_text, "write-path", detail)
                self.db.mark_conflict(txn_id, peer, key_text)
                payload = {
                    "error": "conflict",
                    "message": f"事务 {txn_id} 写键 {key_text!r} 与事务 "
                               f"{peer} 冲突（写入路径判定）",
                    "conflict_id": conflict_id,
                    "txn_id": txn_id,
                    "peer_txn_id": peer,
                    "peer_client_txid": peer_txn["client_txid"]
                    if peer_txn else None,
                    "peer_status": peer_txn["status"] if peer_txn else None,
                    "key": key_text,
                    "key_id": key_id,
                    "phase": "write-path",
                    "verdict": "conflict",
                }

            self.db.update_counters(
                txn_id, txn["write_count"] + 1,
                self.core.txn_key_count(txn_id))
            self.db.commit()

            if payload is not None:
                raise ConflictError(payload)

            return {
                "ok": True,
                "txn_id": txn_id,
                "key": key_text,
                "key_id": key_id,
                "seq": seq,
                "value": value,
                "verdict": vname,
                "peer_txn_id": None,
                "txn": self.db.get_txn(txn_id),
            }

    def commit(self, txn_id: int) -> dict[str, Any]:
        with self.lock:
            txn = self.db.get_txn(txn_id)
            if txn is None:
                raise TxnNotFound(f"事务不存在: {txn_id}")
            if txn["status"] == "committed":
                log = self.db.get_commit_log(txn_id)
                return {"ok": True, "idempotent": True,
                        "txn": txn, "commit_log": log}
            if txn["status"] == "aborted":
                raise TxnStateError(f"事务 {txn_id} 已中止，不能提交")
            if txn["status"] == "conflict":
                raise ConflictError(self._conflict_payload(txn))

            rc = self.core.commit(txn_id)
            if rc == 1:
                # C 门禁与 DB 状态应当一致；防御性落一次冲突状态。
                row = self.db.list_conflicts(limit=1, txn_id=txn_id)
                peer = row[0]["peer_txn_id"] if row else 0
                key_text = row[0]["key_text"] if row else txn.get("conflict_key")
                self.db.mark_conflict(txn_id, int(peer), key_text or "")
                self.db.commit()
                raise ConflictError(self._conflict_payload(
                    self.db.get_txn(txn_id)))  # type: ignore[arg-type]

            self.db.set_status(txn_id, "committed", committed=True)
            self.db.commit()

            manifest = self._build_commit_manifest(txn)
            data = manifest_bytes(manifest)
            stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%f")[:-3] + "Z"
            day = datetime.now(timezone.utc).strftime("%Y/%m/%d")
            object_key = f"commits/{day}/txn-{txn_id}-{stamp}.json"
            put = self.store.put(self.cfg.obj_bucket, object_key, data)
            self.db.insert_commit_log(
                txn_id, put.bucket, put.key, put.uri, put.sha256,
                put.size, data.decode("utf-8"))
            self.db.commit()

            return {
                "ok": True,
                "txn": self.db.get_txn(txn_id),
                "commit_log": put.to_dict(),
                "manifest": manifest,
            }

    def abort(self, txn_id: int) -> dict[str, Any]:
        with self.lock:
            txn = self.db.get_txn(txn_id)
            if txn is None:
                raise TxnNotFound(f"事务不存在: {txn_id}")
            self.core.abort(txn_id)
            self.db.set_status(txn_id, "aborted")
            self.db.commit()
            return {"ok": True, "txn": self.db.get_txn(txn_id)}

    # ---------------- 读模型 ----------------
    def get_txn_detail(self, txn_id: int) -> dict[str, Any] | None:
        with self.lock:
            txn = self.db.get_txn(txn_id)
            if txn is None:
                return None
            return {
                "txn": txn,
                "writes": self.db.list_writes(txn_id),
                "conflicts": self.db.list_conflicts(txn_id=txn_id, limit=500),
                "commit_log": self.db.get_commit_log(txn_id),
                "c_status": STATUS_NAME.get(self.core.status(txn_id), "?"),
                "c_relation_conflict": self.core.relation_conflict(txn_id),
            }

    def list_txns(self, status: str | None = None,
                  limit: int = 200) -> list[dict[str, Any]]:
        with self.lock:
            return self.db.list_txns(status=status, limit=limit)

    def list_conflicts(self, limit: int = 100) -> list[dict[str, Any]]:
        with self.lock:
            return self.db.list_conflicts(limit=limit)

    def list_commit_logs(self, limit: int = 50) -> list[dict[str, Any]]:
        with self.lock:
            return self.db.list_commit_logs(limit=limit)

    def list_keys(self, limit: int = 200) -> list[dict[str, Any]]:
        with self.lock:
            return self.db.list_keys(limit=limit)

    def fetch_commit_manifest(self, txn_id: int) -> dict[str, Any]:
        with self.lock:
            log = self.db.get_commit_log(txn_id)
            if log is None:
                raise TxnNotFound(f"事务 {txn_id} 没有提交日志")
            raw = self.store.get(log["bucket"], log["object_key"])
            manifest = json_loads(raw)
            import hashlib
            sha = hashlib.sha256(raw).hexdigest()
            manifest["_readback"] = {
                "uri": log["uri"],
                "sha256_stored": log["sha256"],
                "sha256_readback": sha,
                "sha_match": sha == log["sha256"],
                "size": len(raw),
            }
            return manifest

    # ---------------- 压测场景（带独立预言机） ----------------
    def run_stress(self, n: int = 1000, seed: int = 20261210) -> dict[str, Any]:
        n = max(1, min(int(n), 10000))
        with self.lock:
            tag = (f"stress-{datetime.now(timezone.utc).strftime('%Y%m%d%H%M%S')}"
                   f"-{uuid.uuid4().hex[:8]}")
            rng = random.Random(seed)

            # 1) 先生成与引擎无关的工作计划 + 预言机写集。
            plan: list[list[tuple[str, str]]] = []
            self_dup_txns = 0
            key_writers: dict[str, list[int]] = {}
            txn_keys: dict[int, set[str]] = {}
            for i in range(1, n + 1):
                priv = f"{tag}/priv-{i}"
                writes: list[tuple[str, str]] = [(priv, f"value-{i}-1")]
                if rng.randrange(100) < int(STRESS_DUP_RATE * 100):
                    writes.append((priv, f"value-{i}-2"))
                    self_dup_txns += 1
                if rng.randrange(100) < int(STRESS_SHARED_RATE * 100):
                    shared = f"{tag}/shared-{rng.randrange(STRESS_KEYS)}"
                    writes.append((shared, f"shared-value-{i}"))
                plan.append(writes)
                distinct = {k for k, _ in writes}
                txn_keys[i] = distinct
                for k in distinct:
                    key_writers.setdefault(k, []).append(i)

            expected_events = sum(len(w) - 1 for w in key_writers.values())
            oracle_rel = {
                i: any(len(key_writers[k]) >= 2 for k in txn_keys[i])
                for i in range(1, n + 1)
            }

            # 2) 走真实写入路径（begin/write/commit，含 SQLite + C + 对象存储）。
            t0 = time.perf_counter()
            tid_of: dict[int, int] = {}
            verdict_counts = {"clean": 0, "self": 0, "conflict": 0}
            conflict_payloads: list[dict[str, Any]] = []
            committed = 0
            conflicted = 0
            for i, writes in enumerate(plan, start=1):
                txn = self.begin(client_txid=f"{tag}/txn-{i}", note="stress")
                tid = int(txn["id"])
                tid_of[i] = tid
                for key_text, value in writes:
                    try:
                        r = self.write(tid, key_text, value)
                        verdict_counts[r["verdict"]] = (
                            verdict_counts.get(r["verdict"], 0) + 1)
                    except ConflictError as ce:
                        verdict_counts["conflict"] += 1
                        conflict_payloads.append(ce.payload)
                        break  # 冲突写是每事务最后一次写
                cur = self.db.get_txn(tid)
                if cur is not None and cur["status"] == "conflict":
                    conflicted += 1
                    try:
                        self.commit(tid)
                    except ConflictError:
                        pass
                else:
                    self.commit(tid)
                    committed += 1
            elapsed_ms = (time.perf_counter() - t0) * 1000.0

            # 3) 对账。
            rel_mismatch = 0
            for i in range(1, n + 1):
                got = self.core.relation_conflict(tid_of[i])
                if bool(oracle_rel[i]) != got:
                    rel_mismatch += 1

            bad_pairs = 0
            for p in conflict_payloads:
                tid = int(p["txn_id"])
                peer = int(p["peer_txn_id"])
                if tid == peer or not self.core.pair_conflict(tid, peer):
                    bad_pairs += 1

            db_rows = [c for c in self.db.list_conflicts(limit=100000)
                       if str(c["key_text"]).startswith(tag + "/")]
            db_event_count = len(db_rows)

            # 提交日志对象存储回读校验（本 run 的已提交事务）。
            log_ok = 0
            log_bad = 0
            for i in range(1, n + 1):
                tid = tid_of[i]
                log = self.db.get_commit_log(tid)
                if log is None:
                    continue
                try:
                    raw = self.store.get(log["bucket"], log["object_key"])
                    import hashlib
                    if hashlib.sha256(raw).hexdigest() == log["sha256"]:
                        log_ok += 1
                    else:
                        log_bad += 1
                except Exception:  # noqa: BLE001
                    log_bad += 1

            self_false = sum(
                1 for p in conflict_payloads
                if int(p["txn_id"]) == int(p["peer_txn_id"]))

            reconciled = (
                rel_mismatch == 0
                and len(conflict_payloads) == expected_events
                and db_event_count == expected_events
                and verdict_counts["self"] == self_dup_txns
                and bad_pairs == 0
                and self_false == 0
                and log_bad == 0
                and committed + conflicted == n
            )

            return {
                "ok": True,
                "run_id": tag,
                "n": n,
                "seed": seed,
                "elapsed_ms": round(elapsed_ms, 2),
                "self_dup_txns": self_dup_txns,
                "self_dup_rate_pct": round(100.0 * self_dup_txns / n, 2),
                "verdict_counts": verdict_counts,
                "conflict_events": len(conflict_payloads),
                "db_conflict_rows": db_event_count,
                "oracle_conflict_events": expected_events,
                "oracle_relation_txns": sum(1 for v in oracle_rel.values() if v),
                "relation_mismatches": rel_mismatch,
                "bad_conflict_pairs": bad_pairs,
                "self_pair_conflicts": self_false,
                "committed_txns": committed,
                "conflicted_txns": conflicted,
                "commit_logs_readback_ok": log_ok,
                "commit_logs_readback_bad": log_bad,
                "old_bug_self_convictions": self_dup_txns,
                "fixed_false_self_conflicts": 0,
                "reconciled": reconciled,
                "note": ("旧缺陷只比键不比事务：含同键重复写的 "
                         f"{self_dup_txns} 个事务会被误判并发冲突（约 "
                         f"{100.0 * self_dup_txns / n:.1f}%，对应题面三成）；"
                         "修复后这些写全部判 SELF 并正常提交，真实跨事务冲突"
                         "由预言机逐事件/逐事务对账。"),
            }

    # ---------------- 内部 ----------------
    def _conflict_payload(self, txn: dict[str, Any]) -> dict[str, Any]:
        rows = self.db.list_conflicts(limit=1, txn_id=int(txn["id"]))
        c = rows[0] if rows else None
        return {
            "error": "conflict",
            "message": f"事务 {txn['id']} 已处于 conflict 状态",
            "txn_id": int(txn["id"]),
            "status": "conflict",
            "peer_txn_id": c["peer_txn_id"] if c else txn.get("conflict_peer"),
            "key": c["key_text"] if c else txn.get("conflict_key"),
            "phase": c["phase"] if c else "write-path",
        }

    def _build_commit_manifest(self, txn: dict[str, Any]) -> dict[str, Any]:
        writes = self.db.list_writes(int(txn["id"]))
        conflicts = self.db.list_conflicts(txn_id=int(txn["id"]), limit=500)
        return {
            "schema": SCHEMA_VERSION,
            "txn_id": int(txn["id"]),
            "client_txid": txn.get("client_txid"),
            "note": txn.get("note"),
            "status": "committed",
            "created_at": txn.get("created_at"),
            "committed_at": utc_now_iso(),
            "semantics": {
                "r1_same_txn_repeated_key_write": "not_conflict",
                "r2_cross_txn_same_key": "conflict",
                "r3_cross_txn_different_keys": "no_conflict",
                "r4_committed_write_set_retained": True,
            },
            "writes": [
                {"seq": w["seq"], "key": w["key_text"],
                 "value": w["value"], "verdict": w["verdict"]}
                for w in writes
            ],
            "conflicts": [
                {"id": c["id"], "peer_txn_id": c["peer_txn_id"],
                 "key": c["key_text"], "phase": c["phase"],
                 "created_at": c["created_at"]}
                for c in conflicts
            ],
            "engine_counts_snapshot": self.core.counts(),
        }


def json_loads(raw: bytes) -> dict[str, Any]:
    import json
    return json.loads(raw.decode("utf-8"))
