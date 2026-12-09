"""db —— 回收记录落数据库的回收表（SQLite，标准库 sqlite3）。

表 reclaim_records 是任务要求的“回收表”：每一次空间回收（服务端写入路径
删除/覆盖对象、显式区间回收、场景演练）都写一行，包含标记量、实际释放量、
回收前后的空闲/段数/碎片率，以及回收结果在对象存储中的坐标。
"""
from __future__ import annotations

import json
import sqlite3
import threading
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

SCHEMA = """
CREATE TABLE IF NOT EXISTS reclaim_records (
    id                 INTEGER PRIMARY KEY AUTOINCREMENT,
    reclaim_id         TEXT    NOT NULL UNIQUE,
    source             TEXT    NOT NULL DEFAULT 'write',
    object_key         TEXT,
    from_block         INTEGER NOT NULL,
    block_count        INTEGER NOT NULL,
    new_free_blocks    INTEGER NOT NULL,
    free_before        INTEGER NOT NULL,
    free_after         INTEGER NOT NULL,
    segments_before    INTEGER NOT NULL,
    segments_after     INTEGER NOT NULL,
    largest_after      INTEGER NOT NULL,
    frag_before        REAL    NOT NULL,
    frag_after         REAL    NOT NULL,
    metric             TEXT    NOT NULL DEFAULT 'segments_per_blocks',
    result_bucket      TEXT,
    result_key         TEXT,
    result_uri         TEXT,
    result_sha256      TEXT,
    manifest_json      TEXT,
    note               TEXT,
    created_at         TEXT    NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_reclaim_created ON reclaim_records(created_at, id);
CREATE INDEX IF NOT EXISTS idx_reclaim_object  ON reclaim_records(object_key);

CREATE TABLE IF NOT EXISTS objects (
    key            TEXT PRIMARY KEY,
    size_bytes     INTEGER NOT NULL,
    block_count    INTEGER NOT NULL,
    start_block    INTEGER NOT NULL,
    state          TEXT NOT NULL DEFAULT 'live',
    created_at     TEXT NOT NULL,
    updated_at     TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_objects_state ON objects(state);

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
        # check_same_thread=False + 自有锁：HTTP 工作线程与测试线程共用。
        self.conn = sqlite3.connect(self.path, check_same_thread=False)
        self.conn.row_factory = sqlite3.Row
        self.conn.execute("PRAGMA journal_mode=WAL;")
        self.conn.execute("PRAGMA foreign_keys=ON;")
        self._lock = threading.RLock()
        with self._lock:
            self.conn.executescript(SCHEMA)
            self.conn.commit()

    def close(self) -> None:
        with self._lock:
            self.conn.close()

    # ---------------- 回收表 ----------------
    def insert_reclaim(self, rec: dict[str, Any]) -> int:
        cols = [
            "reclaim_id", "source", "object_key", "from_block", "block_count",
            "new_free_blocks", "free_before", "free_after",
            "segments_before", "segments_after", "largest_after",
            "frag_before", "frag_after", "metric",
            "result_bucket", "result_key", "result_uri", "result_sha256",
            "manifest_json", "note", "created_at",
        ]
        values = []
        for c in cols:
            v = rec.get(c)
            if c == "manifest_json" and v is not None and not isinstance(v, str):
                v = json.dumps(v, ensure_ascii=False, sort_keys=True)
            if c == "created_at" and v is None:
                v = utc_now_iso()
            if c == "metric" and v is None:
                v = "segments_per_blocks"
            values.append(v)
        placeholders = ",".join("?" for _ in cols)
        with self._lock:
            cur = self.conn.execute(
                f"INSERT INTO reclaim_records ({','.join(cols)}) VALUES ({placeholders})",
                values,
            )
            self.conn.commit()
            return int(cur.lastrowid)

    def list_reclaims(self, limit: int = 50, offset: int = 0) -> tuple[list[dict], int]:
        limit = max(1, min(int(limit), 500))
        offset = max(0, int(offset))
        with self._lock:
            total = int(self.conn.execute(
                "SELECT COUNT(*) AS c FROM reclaim_records").fetchone()["c"])
            rows = self.conn.execute(
                "SELECT * FROM reclaim_records ORDER BY id DESC LIMIT ? OFFSET ?",
                (limit, offset),
            ).fetchall()
        return [dict(r) for r in rows], total

    def get_reclaim(self, reclaim_id: str) -> dict | None:
        with self._lock:
            row = self.conn.execute(
                "SELECT * FROM reclaim_records WHERE reclaim_id=?", (reclaim_id,)
            ).fetchone()
        return dict(row) if row else None

    def reclaim_count(self) -> int:
        with self._lock:
            return int(self.conn.execute("SELECT COUNT(*) AS c FROM reclaim_records").fetchone()["c"])

    # ---------------- 对象表（写入路径元数据） ----------------
    def upsert_object(self, obj: dict[str, Any]) -> None:
        now = utc_now_iso()
        with self._lock:
            self.conn.execute(
                """
                INSERT INTO objects (key, size_bytes, block_count, start_block, state,
                                    created_at, updated_at)
                VALUES (:key,:size_bytes,:block_count,:start_block,'live',:now,:now)
                ON CONFLICT(key) DO UPDATE SET
                    size_bytes=excluded.size_bytes,
                    block_count=excluded.block_count,
                    start_block=excluded.start_block,
                    state='live',
                    updated_at=excluded.updated_at
                """,
                {**obj, "now": now},
            )
            self.conn.commit()

    def get_object(self, key: str) -> dict | None:
        with self._lock:
            row = self.conn.execute("SELECT * FROM objects WHERE key=?", (key,)).fetchone()
        return dict(row) if row else None

    def list_objects(self, include_deleted: bool = False) -> list[dict]:
        sql = "SELECT * FROM objects"
        if not include_deleted:
            sql += " WHERE state='live'"
        sql += " ORDER BY key"
        with self._lock:
            return [dict(r) for r in self.conn.execute(sql).fetchall()]

    def mark_object_deleted(self, key: str) -> None:
        with self._lock:
            self.conn.execute(
                "UPDATE objects SET state='deleted', updated_at=? WHERE key=?",
                (utc_now_iso(), key),
            )
            self.conn.commit()
