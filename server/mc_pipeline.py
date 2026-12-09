"""
mc_pipeline.py — 整理结果落库与入对象存储的流水线。

一次整理产生：
  1. C 引擎的 mca_compact_report（不变量证据）+ 整理前后统计；
  2. 一份 JSON 结果文档，上传到对象存储（本地后端或 S3 兼容后端）；
  3. 一行 compaction_records 记录写入 SQLite“压缩表”，
     其中 free_before == free_after 等不变量与 object_key/etag 齐备。
"""
from __future__ import annotations

import json
import os
import sqlite3
import uuid
from datetime import datetime, timezone
from typing import Dict, Optional

from mc_client import McArena
from objectstore import ObjectStore, ObjectMeta

SCHEMA = """
CREATE TABLE IF NOT EXISTS compaction_records (
    id                    INTEGER PRIMARY KEY AUTOINCREMENT,
    run_id                TEXT NOT NULL UNIQUE,
    created_at            TEXT NOT NULL,
    nblocks               INTEGER NOT NULL,
    block_bytes           INTEGER NOT NULL,
    used_blocks           INTEGER NOT NULL,
    free_before           INTEGER NOT NULL,
    free_after            INTEGER NOT NULL,
    largest_before        INTEGER NOT NULL,
    largest_after         INTEGER NOT NULL,
    holes_before          INTEGER NOT NULL,
    holes_after           INTEGER NOT NULL,
    frag_before           REAL NOT NULL,
    frag_after            REAL NOT NULL,
    moved_blocks          INTEGER NOT NULL,
    handles_relocated     INTEGER NOT NULL,
    bytes_moved           INTEGER NOT NULL,
    compact_ns            INTEGER NOT NULL,
    auto_triggered        INTEGER NOT NULL DEFAULT 0,
    checksum_ok           INTEGER NOT NULL,
    invariants_ok         INTEGER NOT NULL,
    object_backend        TEXT NOT NULL,
    object_bucket         TEXT NOT NULL,
    object_key            TEXT NOT NULL,
    object_etag           TEXT,
    object_size           INTEGER,
    note                  TEXT,
    result_json           TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_compaction_created ON compaction_records(created_at);
"""

BUCKET = os.environ.get("MC_OBJECT_BUCKET", "mc-compaction")


def now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def new_run_id() -> str:
    return "mc-" + datetime.now(timezone.utc).strftime("%Y%m%d%H%M%S") + "-" + uuid.uuid4().hex[:8]


def init_db(db_path: str) -> sqlite3.Connection:
    parent = os.path.dirname(os.path.abspath(db_path))
    os.makedirs(parent, exist_ok=True)
    conn = sqlite3.connect(db_path, check_same_thread=False)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA journal_mode=WAL;")
    conn.executescript(SCHEMA)
    conn.commit()
    return conn


def _doc_for_run(run_id: str, created_at: str, arena: McArena,
                 report: Dict, before_stats: Dict, after_stats: Dict,
                 note: str, auto: bool, meta: Optional[ObjectMeta]) -> Dict:
    return {
        "run_id": run_id,
        "created_at": created_at,
        "engine": arena.version(),
        "pipeline": "mc_compaction_server",
        "request": {"note": note or "", "auto_triggered": bool(auto)},
        "arena": {
            "nblocks": arena.nblocks,
            "block_bytes": arena.block_bytes,
        },
        "before": {
            "used_blocks": before_stats["used_blocks"],
            "free_blocks": before_stats["free_blocks"],
            "largest_free_run": report["largest_before"],
            "hole_count": report["holes_before"],
            "fragmentation_rate": report["frag_before"],
        },
        "after": {
            "used_blocks": after_stats["used_blocks"],
            "free_blocks": after_stats["free_blocks"],
            "largest_free_run": report["largest_after"],
            "hole_count": report["holes_after"],
            "fragmentation_rate": report["frag_after"],
        },
        "invariants": {
            "free_unchanged": bool(report["free_unchanged"]),
            "contiguous_after": bool(report["contiguous_after"]),
            "occupied_preserved": bool(report["occupied_preserved"]),
            "checksum_ok": bool(report["checksum_ok"]),
            "ok": bool(report["ok"]),
            "free_total_before_eq_after": report["free_before"] == report["free_after"],
        },
        "moved": {
            "blocks": report["moved_blocks"],
            "handles_relocated": report["handles_relocated"],
            "bytes": report["bytes_moved"],
            "duration_ns": report["duration_ns"],
        },
        "object": None if meta is None else {
            "backend": meta.backend, "bucket": meta.bucket, "key": meta.key,
            "etag": meta.etag, "size": meta.size,
        },
    }


def run_compaction(conn: sqlite3.Connection, arena: McArena, store: ObjectStore,
                   note: str = "", auto: bool = False,
                   run_id: Optional[str] = None) -> Dict:
    """执行整理 → 上传结果对象 → 写压缩表记录，返回记录 dict。"""
    run_id = run_id or new_run_id()
    created_at = now_iso()

    before = arena.stats()
    report = arena.compact()
    after = arena.stats()
    verify = arena.verify()
    if not verify["ok"]:
        report["ok"] = 0
        report["verify_error"] = verify["error"]

    day = created_at[:10].replace("-", "/")
    key = f"compaction-results/{day}/{run_id}.json"

    # 先构造不含 object 信息的文档以计算（对象元数据回填在上传后）。
    doc = _doc_for_run(run_id, created_at, arena, report, before, after,
                       note, auto, None)
    payload = json.dumps(doc, ensure_ascii=False, indent=2).encode("utf-8")
    meta = store.put(BUCKET, key, payload, "application/json; charset=utf-8")

    doc["object"] = {"backend": meta.backend, "bucket": meta.bucket,
                    "key": meta.key, "etag": meta.etag, "size": meta.size}
    result_json = json.dumps(doc, ensure_ascii=False, indent=2)
    # latest 指针对象（便于前端/运维直接取最近一次结果）。
    try:
        store.put(BUCKET, "compaction-results/latest.json",
                  result_json.encode("utf-8"), "application/json; charset=utf-8")
    except Exception:
        pass

    row = {
        "run_id": run_id, "created_at": created_at,
        "nblocks": arena.nblocks, "block_bytes": arena.block_bytes,
        "used_blocks": after["used_blocks"],
        "free_before": report["free_before"], "free_after": report["free_after"],
        "largest_before": report["largest_before"], "largest_after": report["largest_after"],
        "holes_before": report["holes_before"], "holes_after": report["holes_after"],
        "frag_before": report["frag_before"], "frag_after": report["frag_after"],
        "moved_blocks": report["moved_blocks"],
        "handles_relocated": report["handles_relocated"],
        "bytes_moved": report["bytes_moved"], "compact_ns": report["duration_ns"],
        "auto_triggered": 1 if auto else 0,
        "checksum_ok": 1 if report["checksum_ok"] else 0,
        "invariants_ok": 1 if report["ok"] else 0,
        "object_backend": meta.backend, "object_bucket": meta.bucket,
        "object_key": meta.key, "object_etag": meta.etag, "object_size": meta.size,
        "note": note or "", "result_json": result_json,
    }
    cols = ",".join(row.keys())
    ph = ",".join("?" for _ in row)
    conn.execute(f"INSERT INTO compaction_records ({cols}) VALUES ({ph})",
                 list(row.values()))
    conn.commit()
    rec = conn.execute(
        "SELECT * FROM compaction_records WHERE run_id=?", (run_id,)).fetchone()
    return {"record": dict(rec), "report": report, "before": before,
            "after": after, "object": meta.to_dict(), "doc": doc}


def list_records(conn: sqlite3.Connection, limit: int = 100) -> list:
    rows = conn.execute(
        "SELECT id,run_id,created_at,nblocks,used_blocks,free_before,free_after,"
        "largest_before,largest_after,holes_before,holes_after,frag_before,frag_after,"
        "moved_blocks,handles_relocated,compact_ns,checksum_ok,invariants_ok,"
        "object_backend,object_bucket,object_key,object_etag,object_size,note "
        "FROM compaction_records ORDER BY id DESC LIMIT ?", (int(limit),)).fetchall()
    return [dict(r) for r in rows]
