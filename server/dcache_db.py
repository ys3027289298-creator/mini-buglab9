#!/usr/bin/env python3
"""
目录项缓存的落库层：缓存表 `dcache_entry`（目录缓存表）。

- 默认使用 Python 标准库 sqlite3，数据库文件 data/dcache.db，零外部依赖；
- 若设置环境变量 DCACHE_DSN（PostgreSQL 连接串）且安装了 psycopg2，
  则改用 PostgreSQL（表结构见 schema/postgres_dcache.sql）。

落库采用“镜像同步”：每次 flush 把 C 缓存当前快照（MRU->LRU 顺序、每条命中
次数）upsert 到表中，并删除已被 LRU 淘汰、不再在缓存里的键；服务启动时再
从表中暖启动恢复命中次数。
"""

from __future__ import annotations

import os
import sqlite3
import threading
from datetime import datetime, timezone
from pathlib import Path
from typing import Iterable, Sequence

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SQLITE = REPO_ROOT / "data" / "dcache.db"

SQLITE_DDL = """
CREATE TABLE IF NOT EXISTS dcache_entry (
    cache_key  TEXT PRIMARY KEY,          -- 目录项键（服务端文件路径）
    ino        INTEGER NOT NULL,          -- 解析出的 inode
    hit_count  INTEGER NOT NULL DEFAULT 0,-- 该条累计命中次数（前端展示）
    lru_rank   INTEGER NOT NULL DEFAULT 0,-- 快照序号，0=最近使用(MRU)
    created_at TEXT NOT NULL,
    updated_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS dcache_meta (
    k TEXT PRIMARY KEY,
    v TEXT NOT NULL
);
"""

PG_DDL = """
CREATE TABLE IF NOT EXISTS dcache_entry (
    cache_key  TEXT PRIMARY KEY,
    ino        BIGINT NOT NULL,
    hit_count  BIGINT NOT NULL DEFAULT 0,
    lru_rank   INTEGER NOT NULL DEFAULT 0,
    created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS dcache_meta (
    k TEXT PRIMARY KEY,
    v TEXT NOT NULL
);
"""


def now_iso() -> str:
    return datetime.now(timezone.utc).astimezone().isoformat(timespec="seconds")


class DcacheDB:
    def __init__(self, sqlite_path: str | os.PathLike | None = None, dsn: str | None = None):
        self.lock = threading.RLock()
        self.backend = "sqlite"
        self.dsn = dsn or os.environ.get("DCACHE_DSN")
        self.path = str(sqlite_path or os.environ.get("DCACHE_SQLITE_PATH") or DEFAULT_SQLITE)
        self.conn = None
        if self.dsn:
            try:
                import psycopg2  # type: ignore
            except ImportError:
                psycopg2 = None
            if psycopg2 is not None:
                self.backend = "postgres"
                self.conn = psycopg2.connect(self.dsn)
                self.conn.autocommit = False
                with self.lock:
                    with self.conn.cursor() as cur:
                        cur.execute(PG_DDL)
                    self.conn.commit()
                return
            # 配了 DSN 但没有驱动：回退 SQLite 并显式说明
            self.dsn = None
        Path(self.path).parent.mkdir(parents=True, exist_ok=True)
        self.conn = sqlite3.connect(self.path, check_same_thread=False)
        self.conn.row_factory = sqlite3.Row
        with self.lock:
            self.conn.executescript(SQLITE_DDL)
            self.conn.commit()

    # -- 基础 ----------------------------------------------------------------
    def _ph(self, sql: str) -> str:
        return sql.replace("?", "%s") if self.backend == "postgres" else sql

    def close(self) -> None:
        with self.lock:
            if self.conn is not None:
                self.conn.close()
                self.conn = None

    def table_rows(self) -> int:
        with self.lock:
            cur = self.conn.execute("SELECT COUNT(*) FROM dcache_entry")
            return int(cur.fetchone()[0])

    def meta_set(self, pairs: dict[str, str]) -> None:
        ts = now_iso()
        with self.lock:
            for k, v in pairs.items():
                if self.backend == "postgres":
                    sql = ("INSERT INTO dcache_meta(k,v) VALUES(%s,%s) "
                           "ON CONFLICT(k) DO UPDATE SET v=EXCLUDED.v")
                    self.conn.execute(sql, (k, str(v)))
                else:
                    self.conn.execute(
                        "INSERT INTO dcache_meta(k,v) VALUES(?,?) "
                        "ON CONFLICT(k) DO UPDATE SET v=excluded.v",
                        (k, str(v)))
            self.conn.commit()

    def meta_get(self, key: str) -> str | None:
        with self.lock:
            cur = self.conn.execute(self._ph("SELECT v FROM dcache_meta WHERE k=?"), (key,))
            row = cur.fetchone()
            return row[0] if row else None

    # -- 缓存表镜像 ----------------------------------------------------------
    def mirror(self, rows: Sequence[tuple[str, int, int]], meta: dict[str, str] | None = None) -> int:
        """rows 按 MRU->LRU 顺序给出 (key, ino, hits)。整表镜像同步。"""
        ts = now_iso()
        keys = [r[0] for r in rows]
        with self.lock:
            cur = self.conn.cursor()
            for rank, (key, ino, hits) in enumerate(rows):
                if self.backend == "postgres":
                    cur.execute(
                        "INSERT INTO dcache_entry(cache_key,ino,hit_count,lru_rank,created_at,updated_at) "
                        "VALUES(%s,%s,%s,%s,%s,%s) "
                        "ON CONFLICT(cache_key) DO UPDATE SET ino=EXCLUDED.ino, "
                        "hit_count=EXCLUDED.hit_count, lru_rank=EXCLUDED.lru_rank, "
                        "updated_at=EXCLUDED.updated_at",
                        (key, int(ino), int(hits), rank, ts, ts))
                else:
                    cur.execute(
                        "INSERT INTO dcache_entry(cache_key,ino,hit_count,lru_rank,created_at,updated_at) "
                        "VALUES(?,?,?,?,?,?) "
                        "ON CONFLICT(cache_key) DO UPDATE SET ino=excluded.ino, "
                        "hit_count=excluded.hit_count, lru_rank=excluded.lru_rank, "
                        "updated_at=excluded.updated_at",
                        (key, int(ino), int(hits), rank, ts, ts))
            if keys:
                # 删除已被 LRU 淘汰、不在当前快照中的行
                placeholders = ",".join("?" for _ in keys)
                sql = f"DELETE FROM dcache_entry WHERE cache_key NOT IN ({placeholders})"
                cur.execute(self._ph(sql), keys)
            else:
                cur.execute("DELETE FROM dcache_entry")
            for k, v in (meta or {}).items():
                if self.backend == "postgres":
                    cur.execute(
                        "INSERT INTO dcache_meta(k,v) VALUES(%s,%s) "
                        "ON CONFLICT(k) DO UPDATE SET v=EXCLUDED.v", (k, str(v)))
                else:
                    cur.execute(
                        "INSERT INTO dcache_meta(k,v) VALUES(?,?) "
                        "ON CONFLICT(k) DO UPDATE SET v=excluded.v", (k, str(v)))
            self.conn.commit()
            return len(rows)

    def load_for_restore(self, limit: int | None = None) -> list[tuple[str, int, int]]:
        """按 LRU 从旧到新返回，便于调用方逐条 dc_restore（最后恢复的在 MRU 头）。"""
        sql = ("SELECT cache_key, ino, hit_count FROM dcache_entry "
               "ORDER BY lru_rank DESC, updated_at ASC")
        params: tuple = ()
        if limit is not None:
            sql += " LIMIT ?"
            params = (int(limit),)
        with self.lock:
            cur = self.conn.execute(self._ph(sql), params)
            return [(r[0], int(r[1]), int(r[2])) for r in cur.fetchall()]

    def list_entries(self, limit: int = 500, sort: str = "hits") -> list[dict]:
        if sort == "hits":
            order = "hit_count DESC, cache_key ASC"
        elif sort == "key":
            order = "cache_key ASC"
        else:
            order = "lru_rank ASC"
        sql = f"SELECT cache_key, ino, hit_count, lru_rank, updated_at FROM dcache_entry ORDER BY {order} LIMIT ?"
        with self.lock:
            cur = self.conn.execute(self._ph(sql), (int(limit),))
            return [dict(r) for r in cur.fetchall()]

    def clear(self) -> None:
        with self.lock:
            self.conn.execute("DELETE FROM dcache_entry")
            self.conn.execute("DELETE FROM dcache_meta")
            self.conn.commit()
