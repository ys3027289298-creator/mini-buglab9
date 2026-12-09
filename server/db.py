"""db —— 事务状态、写入记录与冲突记录落数据库（SQLite，标准库 sqlite3）。

任务要求“冲突记录落数据库的事务表、前端按接口显示每个事务的状态”：
  - transactions 是事务表：每个事务一行，status 为
    active/committed/conflict/aborted，冲突时冗余 conflict_peer/conflict_key；
  - conflicts 是冲突记录表：服务端写入路径每判出一次真实跨事务冲突写一行；
  - txn_writes 保存每次写入（含同事务重复写与 verdict）；
  - keys 是字符串键 -> 数值键 id 的登记（C 引擎只吃 uint32）；
  - commit_logs 记录提交日志在对象存储中的坐标与 sha256。
所有写方法只执行 SQL，由 TransactionService 在一次逻辑操作结束时统一 commit。
"""
from __future__ import annotations

import json
import sqlite3
import threading
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

SCHEMA = """
CREATE TABLE IF NOT EXISTS transactions (
    id              INTEGER PRIMARY KEY,          -- 与 C 引擎事务 id 一致
    client_txid     TEXT    UNIQUE,
    status          TEXT    NOT NULL DEFAULT 'active',
    note            TEXT,
    write_count     INTEGER NOT NULL DEFAULT 0,
    key_count       INTEGER NOT NULL DEFAULT 0,
    conflict_count  INTEGER NOT NULL DEFAULT 0,
    conflict_peer   INTEGER,
    conflict_key    TEXT,
    created_at      TEXT    NOT NULL,
    updated_at      TEXT    NOT NULL,
    committed_at    TEXT
);
CREATE INDEX IF NOT EXISTS idx_txns_status ON transactions(status, id);

CREATE TABLE IF NOT EXISTS keys (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    key_text        TEXT    NOT NULL UNIQUE,
    first_txn_id    INTEGER,
    writer_count    INTEGER NOT NULL DEFAULT 0,
    created_at      TEXT    NOT NULL
);

CREATE TABLE IF NOT EXISTS txn_writes (
    id          INTEGER PRIMARY KEY AUTOINCREMENT,
    txn_id      INTEGER NOT NULL REFERENCES transactions(id),
    key_id      INTEGER NOT NULL REFERENCES keys(id),
    key_text    TEXT    NOT NULL,
    seq         INTEGER NOT NULL,
    value       TEXT,
    verdict     TEXT    NOT NULL,               -- clean | self | conflict
    created_at  TEXT    NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_writes_txn ON txn_writes(txn_id, seq);
CREATE INDEX IF NOT EXISTS idx_writes_key ON txn_writes(key_id);

CREATE TABLE IF NOT EXISTS conflicts (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    txn_id          INTEGER NOT NULL,           -- 触发冲突的新事务（后来者）
    peer_txn_id     INTEGER NOT NULL,           -- 键的首个写者（常为已提交事务）
    key_id          INTEGER,
    key_text        TEXT    NOT NULL,
    phase           TEXT    NOT NULL DEFAULT 'write-path',
    detail          TEXT,
    created_at      TEXT    NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_conflicts_txn ON conflicts(txn_id, id);
CREATE INDEX IF NOT EXISTS idx_conflicts_key ON conflicts(key_text);

CREATE TABLE IF NOT EXISTS commit_logs (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    txn_id        INTEGER NOT NULL UNIQUE,
    bucket        TEXT    NOT NULL,
    object_key    TEXT    NOT NULL,
    uri           TEXT    NOT NULL,
    sha256        TEXT    NOT NULL,
    size_bytes    INTEGER NOT NULL,
    manifest_json TEXT    NOT NULL,
    created_at    TEXT    NOT NULL
);

CREATE TABLE IF NOT EXISTS meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);
"""


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"


class Database:
    def __init__(self, path: str | Path = ":memory:"):
        self.path = str(path)
        if self.path != ":memory:":
            Path(self.path).parent.mkdir(parents=True, exist_ok=True)
        # check_same_thread=False + 服务层自有锁；HTTP 工作线程与测试线程共用。
        self.conn = sqlite3.connect(self.path, check_same_thread=False)
        self.conn.row_factory = sqlite3.Row
        self.conn.execute("PRAGMA journal_mode=WAL;")
        self.conn.execute("PRAGMA synchronous=NORMAL;")
        self.conn.execute("PRAGMA foreign_keys=ON;")
        self._lock = threading.RLock()
        with self._lock:
            self.conn.executescript(SCHEMA)
            self.conn.commit()

    def close(self) -> None:
        with self._lock:
            self.conn.close()

    def commit(self) -> None:
        with self._lock:
            self.conn.commit()

    # ---------------- 事务表 ----------------
    def next_txn_id(self) -> int:
        with self._lock:
            row = self.conn.execute(
                "SELECT COALESCE(MAX(id),0)+1 AS n FROM transactions").fetchone()
            return int(row["n"])

    def insert_txn(self, txn_id: int, client_txid: str | None,
                   note: str | None) -> None:
        now = utc_now_iso()
        with self._lock:
            self.conn.execute(
                """INSERT INTO transactions
                   (id, client_txid, status, note, created_at, updated_at)
                   VALUES (?,?, 'active', ?, ?, ?)""",
                (txn_id, client_txid or f"txn-{txn_id}", note, now, now))

    def get_txn(self, txn_id: int) -> dict[str, Any] | None:
        with self._lock:
            row = self.conn.execute(
                "SELECT * FROM transactions WHERE id=?", (txn_id,)).fetchone()
        return dict(row) if row else None

    def get_txn_by_client(self, client_txid: str) -> dict[str, Any] | None:
        with self._lock:
            row = self.conn.execute(
                "SELECT * FROM transactions WHERE client_txid=?",
                (client_txid,)).fetchone()
        return dict(row) if row else None

    def list_txns(self, status: str | None = None,
                  limit: int = 200) -> list[dict[str, Any]]:
        limit = max(1, min(int(limit), 10000))
        with self._lock:
            if status:
                rows = self.conn.execute(
                    "SELECT * FROM transactions WHERE status=? "
                    "ORDER BY id DESC LIMIT ?", (status, limit)).fetchall()
            else:
                rows = self.conn.execute(
                    "SELECT * FROM transactions ORDER BY id DESC LIMIT ?",
                    (limit,)).fetchall()
        return [dict(r) for r in rows]

    def update_counters(self, txn_id: int, write_count: int,
                        key_count: int) -> None:
        with self._lock:
            self.conn.execute(
                "UPDATE transactions SET write_count=?, key_count=?, "
                "updated_at=? WHERE id=?",
                (write_count, key_count, utc_now_iso(), txn_id))

    def mark_conflict(self, txn_id: int, peer_id: int, key_text: str) -> None:
        with self._lock:
            self.conn.execute(
                """UPDATE transactions
                   SET status='conflict', conflict_count=conflict_count+1,
                       conflict_peer=?, conflict_key=?, updated_at=?
                   WHERE id=?""",
                (peer_id, key_text, utc_now_iso(), txn_id))

    def set_status(self, txn_id: int, status: str,
                   committed: bool = False) -> None:
        now = utc_now_iso()
        with self._lock:
            if committed:
                self.conn.execute(
                    "UPDATE transactions SET status=?, updated_at=?, "
                    "committed_at=? WHERE id=?",
                    (status, now, now, txn_id))
            else:
                self.conn.execute(
                    "UPDATE transactions SET status=?, updated_at=? WHERE id=?",
                    (status, now, txn_id))

    # ---------------- 键登记 ----------------
    def get_key_by_text(self, key_text: str) -> dict[str, Any] | None:
        with self._lock:
            row = self.conn.execute(
                "SELECT * FROM keys WHERE key_text=?", (key_text,)).fetchone()
        return dict(row) if row else None

    def insert_key(self, key_text: str) -> int:
        with self._lock:
            cur = self.conn.execute(
                "INSERT INTO keys (key_text, created_at) VALUES (?,?)",
                (key_text, utc_now_iso()))
            return int(cur.lastrowid)

    def set_key_writer(self, key_id: int, first_txn_id: int,
                       writer_count: int) -> None:
        with self._lock:
            self.conn.execute(
                "UPDATE keys SET first_txn_id=?, writer_count=? WHERE id=?",
                (first_txn_id, writer_count, key_id))

    def inc_key_writers(self, key_id: int) -> None:
        with self._lock:
            self.conn.execute(
                "UPDATE keys SET writer_count=writer_count+1 WHERE id=?",
                (key_id,))

    def list_keys(self, limit: int = 200) -> list[dict[str, Any]]:
        with self._lock:
            rows = self.conn.execute(
                "SELECT * FROM keys ORDER BY id DESC LIMIT ?",
                (max(1, min(int(limit), 10000)),)).fetchall()
        return [dict(r) for r in rows]

    # ---------------- 写入 / 冲突 ----------------
    def insert_write(self, txn_id: int, key_id: int, key_text: str,
                     seq: int, value: str | None, verdict: str) -> int:
        with self._lock:
            cur = self.conn.execute(
                """INSERT INTO txn_writes
                   (txn_id, key_id, key_text, seq, value, verdict, created_at)
                   VALUES (?,?,?,?,?,?,?)""",
                (txn_id, key_id, key_text, seq, value, verdict,
                 utc_now_iso()))
            return int(cur.lastrowid)

    def list_writes(self, txn_id: int) -> list[dict[str, Any]]:
        with self._lock:
            rows = self.conn.execute(
                "SELECT * FROM txn_writes WHERE txn_id=? ORDER BY seq, id",
                (txn_id,)).fetchall()
        return [dict(r) for r in rows]

    def insert_conflict(self, txn_id: int, peer_txn_id: int, key_id: int,
                        key_text: str, phase: str,
                        detail: dict[str, Any] | None = None) -> int:
        with self._lock:
            cur = self.conn.execute(
                """INSERT INTO conflicts
                   (txn_id, peer_txn_id, key_id, key_text, phase, detail,
                    created_at)
                   VALUES (?,?,?,?,?,?,?)""",
                (txn_id, peer_txn_id, key_id, key_text, phase,
                 json.dumps(detail, ensure_ascii=False, sort_keys=True)
                 if detail is not None else None,
                 utc_now_iso()))
            return int(cur.lastrowid)

    def list_conflicts(self, limit: int = 100,
                       txn_id: int | None = None) -> list[dict[str, Any]]:
        limit = max(1, min(int(limit), 10000))
        with self._lock:
            if txn_id is not None:
                rows = self.conn.execute(
                    "SELECT * FROM conflicts WHERE txn_id=? "
                    "ORDER BY id DESC LIMIT ?", (txn_id, limit)).fetchall()
            else:
                rows = self.conn.execute(
                    "SELECT * FROM conflicts ORDER BY id DESC LIMIT ?",
                    (limit,)).fetchall()
        return [dict(r) for r in rows]

    # ---------------- 提交日志坐标 ----------------
    def insert_commit_log(self, txn_id: int, bucket: str, object_key: str,
                         uri: str, sha256: str, size: int,
                         manifest_json: str) -> int:
        with self._lock:
            cur = self.conn.execute(
                """INSERT INTO commit_logs
                   (txn_id, bucket, object_key, uri, sha256, size_bytes,
                    manifest_json, created_at)
                   VALUES (?,?,?,?,?,?,?,?)""",
                (txn_id, bucket, object_key, uri, sha256, size,
                 manifest_json, utc_now_iso()))
            return int(cur.lastrowid)

    def get_commit_log(self, txn_id: int) -> dict[str, Any] | None:
        with self._lock:
            row = self.conn.execute(
                "SELECT * FROM commit_logs WHERE txn_id=?", (txn_id,)).fetchone()
        return dict(row) if row else None

    def list_commit_logs(self, limit: int = 50) -> list[dict[str, Any]]:
        with self._lock:
            rows = self.conn.execute(
                "SELECT id, txn_id, bucket, object_key, uri, sha256, "
                "size_bytes, created_at FROM commit_logs "
                "ORDER BY id DESC LIMIT ?",
                (max(1, min(int(limit), 10000)),)).fetchall()
        return [dict(r) for r in rows]

    # ---------------- 统计 ----------------
    def table_counts(self) -> dict[str, int]:
        with self._lock:
            out = {}
            for t in ("transactions", "keys", "txn_writes", "conflicts",
                      "commit_logs"):
                out[t] = int(self.conn.execute(
                    f"SELECT COUNT(*) AS c FROM {t}").fetchone()["c"])
            return out
