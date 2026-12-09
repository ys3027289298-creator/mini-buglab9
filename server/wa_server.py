#!/usr/bin/env python3
"""
wa_server.py —— 写放大服务端

写入路径（题面要求的服务端统计位置）：
  HTTP POST /api/batches
    -> 对每一次逻辑写入调用 C 核心 wa_frame_write()，把块帧真正追加到
       data/wa_data.bin（物理落盘字节 = C 返回值）
    -> fstat 取文件大小增量作为盘上实测，与计数互相核对
    -> 每批一行统计写入 SQLite 表 wa_batch_stats（结果落数据库统计表）
    -> 该批的逐条原始计数（每次写入的逻辑/帧字节/块数）写成 JSON 对象
       放进对象存储（本地 bucket/key 布局，接口与 S3 put/get 同形）
    -> 返回每批的放大比 phys/logical（logical=0 时为 0、has_traffic=false）

前端页面 server/web/index.html 由本服务直接托管，通过 /api/batches
按批显示放大比。全部依赖只有 Python 标准库 + 仓库自带 C 核心，无外部服务。

启动：
  python3 server/wa_server.py --host 127.0.0.1 --port 18080 --home server/runtime
  （或 make serve）
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import socket
import sqlite3
import sys
import threading
import uuid
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

sys.path.insert(0, str(Path(__file__).resolve().parent))
from wa_core import WaCore, GEARS, WA_COMMIT_BYTES, human_bytes  # noqa: E402

WEB_INDEX = Path(__file__).resolve().parent / "web" / "index.html"
RAW_BUCKET = "wa-raw-counts"
SCHEMA_VERSION = "wa-raw-counts/v1"


def now_iso() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


# ----------------------------------------------------------------------
# 对象存储：本地文件系统实现，bucket/key + 元数据 + sha256，put/get/list
# 接口形状与 S3 兼容；离线验收用它核对“原始计数进对象存储”。
# ----------------------------------------------------------------------
class LocalObjectStore:
    def __init__(self, root: Path):
        self.root = Path(root)
        self.root.mkdir(parents=True, exist_ok=True)

    @staticmethod
    def _safe_key(key: str) -> Path:
        # 禁止绝对路径与 .. 穿越；key 内允许 / 分层。
        parts = [p for p in key.replace("\\", "/").split("/") if p not in ("", ".", "..")]
        if not parts:
            raise ValueError(f"非法对象 key: {key!r}")
        return Path(*parts)

    def put(self, bucket: str, key: str, data: bytes,
            content_type: str = "application/json") -> dict:
        if not bucket or "/" in bucket or ".." in bucket:
            raise ValueError(f"非法 bucket: {bucket!r}")
        obj_path = self.root / bucket / self._safe_key(key)
        obj_path.parent.mkdir(parents=True, exist_ok=True)
        tmp = obj_path.with_name(obj_path.name + ".tmp")
        tmp.write_bytes(data)
        os.replace(tmp, obj_path)
        meta = {
            "bucket": bucket,
            "key": key,
            "size": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
            "content_type": content_type,
            "stored_at": now_iso(),
            "backend": "local-filesystem",
        }
        meta_path = obj_path.with_name(obj_path.name + ".meta.json")
        meta_path.write_text(json.dumps(meta, ensure_ascii=False, indent=2),
                              encoding="utf-8")
        return meta

    def get(self, bucket: str, key: str) -> bytes:
        obj_path = self.root / bucket / self._safe_key(key)
        return obj_path.read_bytes()

    def exists(self, bucket: str, key: str) -> bool:
        return (self.root / bucket / self._safe_key(key)).is_file()


# ----------------------------------------------------------------------
# 服务：持有 C 核心、数据文件 fd、SQLite、对象存储与写串行锁
# ----------------------------------------------------------------------
class WaService:
    def __init__(self, home: Path | str, core: WaCore | None = None):
        self.home = Path(home)
        (self.home / "data").mkdir(parents=True, exist_ok=True)
        (self.home / "db").mkdir(parents=True, exist_ok=True)
        self.store = LocalObjectStore(self.home / "objects")
        self.db_path = self.home / "db" / "wa_stats.sqlite3"
        self.data_path = self.home / "data" / "wa_data.bin"
        self.core = core or WaCore()
        self.node = f"{socket.gethostname()}:{os.getpid()}"
        self.write_lock = threading.Lock()
        # 服务生命周期内一个追加 fd；所有块帧经 C write() 落到这里。
        self.data_fd = os.open(str(self.data_path),
                               os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
        self._init_db()

    def _db_conn(self) -> sqlite3.Connection:
        conn = sqlite3.connect(str(self.db_path), timeout=30)
        conn.row_factory = sqlite3.Row
        return conn

    def _init_db(self) -> None:
        with self._db_conn() as conn:
            conn.execute(
                """
                CREATE TABLE IF NOT EXISTS wa_batch_stats (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    batch_id TEXT NOT NULL UNIQUE,
                    created_at TEXT NOT NULL,
                    node TEXT NOT NULL,
                    block_size INTEGER NOT NULL,
                    write_count INTEGER NOT NULL,
                    logical_bytes INTEGER NOT NULL,
                    physical_bytes INTEGER NOT NULL,
                    disk_appended_bytes INTEGER NOT NULL,
                    disk_allocated_bytes INTEGER NOT NULL,
                    amp_ratio REAL NOT NULL,
                    has_traffic INTEGER NOT NULL,
                    raw_object_bucket TEXT NOT NULL,
                    raw_object_key TEXT NOT NULL,
                    note TEXT
                )
                """
            )
            conn.execute(
                "CREATE INDEX IF NOT EXISTS idx_wa_batch_created "
                "ON wa_batch_stats(created_at, id)"
            )

    def close(self) -> None:
        try:
            os.close(self.data_fd)
        except OSError:
            pass

    # ---- 写入路径核心：建批 -> 真实块帧落盘 -> 原始对象 -> DB 行 ----
    def create_batch(self, block_size: int, lengths: list[int],
                     note: str | None = None) -> dict:
        if not isinstance(block_size, int) or block_size <= 0:
            raise ValueError("block_size 必须是正整数")
        if not lengths:
            raise ValueError("至少要有一次写入")
        for L in lengths:
            if not isinstance(L, int) or L < 0:
                raise ValueError("每次写入的逻辑长度必须是非负整数")

        batch_id = "b" + datetime.now().strftime("%Y%m%dT%H%M%S") + "-" + uuid.uuid4().hex[:8]
        created_at = now_iso()

        with self.write_lock:
            before = os.fstat(self.data_fd).st_size
            per_write = []
            logical_total = 0
            physical_total = 0
            for seq, L in enumerate(lengths):
                payload = (b"WA" * ((L // 2) + 1))[:L] if L else b""
                frame_bytes = self.core.frame_write(self.data_fd, payload, block_size)
                blocks = self.core.physical_for(L, block_size) // (block_size + WA_COMMIT_BYTES) \
                    if L else 0
                per_write.append({
                    "seq": seq,
                    "logical_len": L,
                    "frame_bytes": frame_bytes,
                    "blocks": blocks,
                })
                logical_total += L
                physical_total += frame_bytes

            os.fsync(self.data_fd)
            st = os.fstat(self.data_fd)
            disk_appended = st.st_size - before
            disk_allocated = st.st_blocks * 512

            # 计数口径与盘上实测必须一致；不一致说明路径失真，直接判失败。
            if disk_appended != physical_total:
                raise RuntimeError(
                    f"落盘字节不符：帧计数 phys={physical_total}，"
                    f"fstat 增量={disk_appended}")

            ratio = self.core.ratio_of(logical_total, physical_total)
            has_traffic = logical_total > 0

            raw = {
                "schema": SCHEMA_VERSION,
                "batch_id": batch_id,
                "created_at": created_at,
                "node": self.node,
                "block_size": block_size,
                "note": note,
                "summary": {
                    "write_count": len(lengths),
                    "logical_bytes": logical_total,
                    "physical_bytes": physical_total,
                    "disk_appended_bytes": disk_appended,
                    "disk_allocated_bytes": disk_allocated,
                    "amp_ratio": ratio,
                    "has_traffic": has_traffic,
                },
                "writes": per_write,
            }
            raw_key = f"raw/{datetime.now().strftime('%Y/%m/%d')}/{batch_id}.json"
            meta = self.store.put(
                RAW_BUCKET, raw_key,
                json.dumps(raw, ensure_ascii=False, indent=2).encode("utf-8"),
            )

            row = {
                "batch_id": batch_id,
                "created_at": created_at,
                "node": self.node,
                "block_size": block_size,
                "write_count": len(lengths),
                "logical_bytes": logical_total,
                "physical_bytes": physical_total,
                "disk_appended_bytes": disk_appended,
                "disk_allocated_bytes": disk_allocated,
                "amp_ratio": ratio,
                "has_traffic": 1 if has_traffic else 0,
                "raw_object_bucket": RAW_BUCKET,
                "raw_object_key": raw_key,
                "note": note,
            }
            with self._db_conn() as conn:
                conn.execute(
                    """
                    INSERT INTO wa_batch_stats (
                        batch_id, created_at, node, block_size, write_count,
                        logical_bytes, physical_bytes, disk_appended_bytes,
                        disk_allocated_bytes, amp_ratio, has_traffic,
                        raw_object_bucket, raw_object_key, note)
                    VALUES (
                        :batch_id, :created_at, :node, :block_size, :write_count,
                        :logical_bytes, :physical_bytes, :disk_appended_bytes,
                        :disk_allocated_bytes, :amp_ratio, :has_traffic,
                        :raw_object_bucket, :raw_object_key, :note)
                    """, row,
                )

        return self.batch_dict(row, meta)

    @staticmethod
    def batch_dict(row: sqlite3.Row | dict, meta: dict | None = None) -> dict:
        d = dict(row)
        d["has_traffic"] = bool(d.get("has_traffic"))
        d["raw_object"] = {
            "bucket": d.pop("raw_object_bucket", RAW_BUCKET),
            "key": d.pop("raw_object_key", ""),
            **(meta or {}),
        }
        return d

    def list_batches(self, limit: int = 200) -> list[dict]:
        with self._db_conn() as conn:
            rows = conn.execute(
                "SELECT * FROM wa_batch_stats ORDER BY id DESC LIMIT ?",
                (max(1, min(limit, 2000)),),
            ).fetchall()
        return [self.batch_dict(r) for r in rows]

    def get_batch(self, batch_id: str) -> dict | None:
        with self._db_conn() as conn:
            row = conn.execute(
                "SELECT * FROM wa_batch_stats WHERE batch_id=?", (batch_id,)
            ).fetchone()
        return self.batch_dict(row) if row else None

    def totals(self) -> dict:
        with self._db_conn() as conn:
            r = conn.execute(
                "SELECT COUNT(*) AS batches, COALESCE(SUM(write_count),0) AS writes, "
                "COALESCE(SUM(logical_bytes),0) AS logical, "
                "COALESCE(SUM(physical_bytes),0) AS physical "
                "FROM wa_batch_stats"
            ).fetchone()
        logical, physical = int(r["logical"]), int(r["physical"])
        return {
            "batch_count": int(r["batches"]),
            "write_count": int(r["writes"]),
            "logical_bytes": logical,
            "physical_bytes": physical,
            "amp_ratio": self.core.ratio_of(logical, physical),
            "has_traffic": logical > 0,
        }

    def get_raw_object(self, batch_id: str) -> tuple[bytes, str] | None:
        batch = self.get_batch(batch_id)
        if not batch:
            return None
        key = batch["raw_object"]["key"]
        bucket = batch["raw_object"]["bucket"]
        if not self.store.exists(bucket, key):
            return None
        return self.store.get(bucket, key), key


# ----------------------------------------------------------------------
# HTTP 处理
# ----------------------------------------------------------------------
def make_handler(service: WaService):
    class Handler(BaseHTTPRequestHandler):
        server_version = "WaServer/1.0"

        def log_message(self, fmt, *args):  # 简洁访问日志到 stderr
            sys.stderr.write("[wa] %s - %s\n" % (self.address_string(), fmt % args))

        def _json(self, obj, status: int = 200):
            body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def _html(self, body: bytes, status: int = 200):
            self.send_response(status)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _read_json(self) -> dict:
            length = int(self.headers.get("Content-Length", 0) or 0)
            if length <= 0:
                return {}
            raw = self.rfile.read(length)
            try:
                data = json.loads(raw.decode("utf-8"))
            except json.JSONDecodeError as exc:
                raise ValueError(f"请求体不是合法 JSON: {exc}")
            if not isinstance(data, dict):
                raise ValueError("请求体必须是 JSON 对象")
            return data

        def do_GET(self):
            try:
                path = urlparse(self.path).path
                if path in ("/", "/index.html"):
                    if not WEB_INDEX.is_file():
                        self._json({"error": f"前端文件缺失: {WEB_INDEX}"}, 500)
                    else:
                        self._html(WEB_INDEX.read_bytes())
                    return
                if path == "/api/health":
                    self._json({"ok": True, "service": "wa-server",
                                "node": service.node, "gears": GEARS,
                                "commit_bytes_per_block": WA_COMMIT_BYTES})
                    return
                if path == "/api/stats":
                    self._json(service.totals())
                    return
                if path == "/api/batches":
                    qs = urlparse(self.path).query
                    limit = 200
                    if "limit=" in qs:
                        try:
                            limit = int(qs.split("limit=", 1)[1].split("&", 1)[0])
                        except ValueError:
                            pass
                    batches = service.list_batches(limit)
                    self._json({"batches": batches, "totals": service.totals()})
                    return
                if path.startswith("/api/batches/"):
                    bid = path.rsplit("/", 1)[-1]
                    batch = service.get_batch(bid)
                    if not batch:
                        self._json({"error": f"批次不存在: {bid}"}, 404)
                    else:
                        self._json(batch)
                    return
                if path.startswith("/api/raw/"):
                    bid = path.rsplit("/", 1)[-1]
                    found = service.get_raw_object(bid)
                    if found is None:
                        self._json({"error": f"原始计数对象不存在: {bid}"}, 404)
                        return
                    data, key = found
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json; charset=utf-8")
                    self.send_header("Content-Length", str(len(data)))
                    self.send_header("X-Object-Key", key)
                    self.end_headers()
                    self.wfile.write(data)
                    return
                self._json({"error": "not found", "path": path}, 404)
            except BrokenPipeError:
                pass
            except Exception as exc:  # noqa: BLE001 - 任何处理错误都回 JSON
                self._json({"error": f"{type(exc).__name__}: {exc}"}, 500)

        def do_POST(self):
            try:
                path = urlparse(self.path).path
                data = self._read_json()
                if path == "/api/batches":
                    lengths = self._resolve_lengths(data)
                    batch = service.create_batch(
                        int(data.get("block_size", 4096)),
                        lengths, note=data.get("note"),
                    )
                    self._json(batch, 201)
                    return
                if path == "/api/sweep":
                    per_gear = int(data.get("writes_per_gear", 16))
                    per_gear = max(1, min(per_gear, 100000))
                    sweep_id = uuid.uuid4().hex[:8]
                    created = []
                    ratios = []
                    for B in GEARS:
                        b = service.create_batch(
                            B, [B] * per_gear,
                            note=f"block-sweep:{sweep_id}",
                        )
                        created.append(b)
                        ratios.append(b["amp_ratio"])
                    decreasing = all(ratios[i] > ratios[i + 1] for i in range(len(ratios) - 1))
                    self._json({"sweep_id": sweep_id,
                                "block_sizes": GEARS,
                                "ratios": ratios,
                                "monotonic_decreasing": decreasing,
                                "batches": created}, 201)
                    return
                if path == "/api/stress":
                    B = int(data.get("block_size", 512))
                    L = int(data.get("write_len", 512))
                    N = int(data.get("write_count", 10000))
                    N = max(1, min(N, 1_000_000))
                    batch = service.create_batch(
                        B, [L] * N, note=data.get("note", "stress-10k"))
                    self._json(batch, 201)
                    return
                self._json({"error": "not found", "path": path}, 404)
            except ValueError as exc:
                self._json({"error": str(exc)}, 400)
            except Exception as exc:  # noqa: BLE001
                self._json({"error": f"{type(exc).__name__}: {exc}"}, 500)

        @staticmethod
        def _resolve_lengths(data: dict) -> list[int]:
            if isinstance(data.get("writes"), list) and data["writes"]:
                try:
                    return [int(x) for x in data["writes"]]
                except (TypeError, ValueError) as exc:
                    raise ValueError(f"writes 必须是整数长度数组: {exc}")
            if "write_len" in data or "write_count" in data:
                L = int(data.get("write_len", 0))
                N = int(data.get("write_count", 1))
                if N < 1:
                    raise ValueError("write_count 必须 >= 1")
                return [L] * N
            if "logical_bytes" in data:
                total = int(data["logical_bytes"])
                if total < 0:
                    raise ValueError("logical_bytes 不能为负")
                return [total]  # 整批作为一次逻辑写入
            raise ValueError("请求需要 writes / write_len+write_count / logical_bytes 之一")

    return Handler


def build_server(home: Path | str, host: str = "127.0.0.1", port: int = 0,
                 core: WaCore | None = None) -> tuple[ThreadingHTTPServer, WaService]:
    service = WaService(home, core=core)
    httpd = ThreadingHTTPServer((host, port), make_handler(service))
    httpd.daemon_threads = True
    return httpd, service


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="写放大统计服务端")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=18080)
    ap.add_argument("--home", default="server/runtime",
                     help="运行态目录（data/db/objects），默认 server/runtime")
    args = ap.parse_args(argv)

    home = Path(args.home)
    if not home.is_absolute():
        home = Path.cwd() / home
    httpd, service = build_server(home, args.host, args.port)
    actual_port = httpd.server_address[1]
    print(f"WA_SERVER_READY http://{args.host}:{actual_port} home={home}", flush=True)
    print(f"  前端: http://{args.host}:{actual_port}/", flush=True)
    print(f"  健康: http://{args.host}:{actual_port}/api/health", flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.shutdown()
        service.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
