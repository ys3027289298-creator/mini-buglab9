#!/usr/bin/env python3
"""
mc_server.py — 内存碎片整理服务端。

内存路径：每个 API 请求都通过 ctypes 调用 libmemcompact.so 的 mca_*
分配/释放请求块；/api/workload 构造碎片，/api/compact 在 C 核心上执行
整理，流水线把记录写入 SQLite compaction_records 压缩表，并把结果
JSON 上传到对象存储。前端静态文件位于 ../web，碎片率通过
GET /api/fragmentation 暴露。

环境变量：
  MC_HOST(127.0.0.1) MC_PORT(8080) MC_BLOCKS(1024) MC_BLOCK_BYTES(16)
  MC_DB(var/mc.db) MC_OBJECT_STORE(local|s3) MC_OBJECT_ROOT(var/objectstore)
  MC_INITIAL_FRAGMENT(1)
用法：python3 server/mc_server.py [port]
"""
from __future__ import annotations

import json
import mimetypes
import os
import sys
import threading
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from mc_client import McArena, load_lib, LibNotFound  # noqa: E402
from objectstore import make_store  # noqa: E402
from mc_pipeline import init_db, run_compaction, list_records, BUCKET  # noqa: E402
from mc_workload import build_fragmented, run_fixed_stress, rle_from_bitmap  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB_DIR = os.path.join(ROOT, "web")

HOST = os.environ.get("MC_HOST", "127.0.0.1")
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else int(os.environ.get("MC_PORT", "8080"))
NBLOCKS = int(os.environ.get("MC_BLOCKS", "1024"))
BLOCK_BYTES = int(os.environ.get("MC_BLOCK_BYTES", "16"))
DB_PATH = os.environ.get("MC_DB", os.path.join(ROOT, "var", "mc.db"))
INITIAL_FRAGMENT = os.environ.get("MC_INITIAL_FRAGMENT", "1") not in ("0", "false", "False")


class Engine:
    """持有 C 竞技场、SQLite 连接与对象存储；所有方法线程安全。"""

    def __init__(self):
        self.lock = threading.RLock()
        self.lib = load_lib()
        self.arena = McArena(NBLOCKS, BLOCK_BYTES, lib=self.lib, auto_compact=True)
        self.db = init_db(DB_PATH)
        self.store = make_store()
        self.started_at = None
        if INITIAL_FRAGMENT:
            plan = build_fragmented(self.arena, seed=20261209)
            self._initial_plan = plan
        else:
            self._initial_plan = None

    def touch_request_memory(self) -> None:
        """服务端内存路径钩子：每个 API 请求在 C 竞技场申请并释放一个请求块。"""
        with self.lock:
            hid = self.arena.alloc(1)
            if hid:
                self.arena.free(hid)

    def fragmentation(self) -> dict:
        with self.lock:
            st = self.arena.stats()
            st["fragmentation_percent"] = round(st["fragmentation_rate"] * 100, 2)
            st["free_percent"] = round(100.0 * st["free_blocks"] / st["nblocks"], 2)
            st["used_percent"] = round(100.0 * st["used_blocks"] / st["nblocks"], 2)
            st["engine_version"] = self.arena.version()
            st["db_path"] = DB_PATH
            st["object_backend"] = self.store.backend
            st["object_bucket"] = BUCKET
            st["initial_layout"] = None if self._initial_plan is None else {
                k: self._initial_plan[k] for k in
                ("free_blocks", "free_ratio", "hole_count", "largest_hole", "request")}
            return st

    def state_map(self) -> dict:
        with self.lock:
            st = self.arena.stats()
            bm = self.arena.used_bitmap()
            rle = rle_from_bitmap(bm)
            if len(rle) <= 8192:
                return {"nblocks": NBLOCKS, "mode": "rle", "rle": rle, "stats": st}
            buckets = 2048
            out = []
            for b in range(buckets):
                lo = b * NBLOCKS // buckets
                hi = (b + 1) * NBLOCKS // buckets
                out.append([lo, hi - lo, int(sum(bm[lo:hi]))])
            return {"nblocks": NBLOCKS, "mode": "buckets", "buckets": out, "stats": st}

    def workload(self, seed: int) -> dict:
        with self.lock:
            self.arena.close()
            self.arena = McArena(NBLOCKS, BLOCK_BYTES, lib=self.lib, auto_compact=True)
            plan = build_fragmented(self.arena, seed=seed)
            return {"ok": True, "plan": {k: v for k, v in plan.items() if k != "stats"},
                    "stats": self.arena.stats()}

    def try_alloc(self, n: int) -> dict:
        with self.lock:
            if not (1 <= n <= NBLOCKS):
                return {"ok": False, "error": f"n 必须在 1..{NBLOCKS}"}
            before = self.arena.stats()
            hid = self.arena.alloc(n, raw=True)  # 演示整理前的真实首次适配行为
            if hid:
                info = self.arena.info(hid)
                return {"ok": True, "handle_id": hid, "offset": info["offset"],
                        "length": info["length"], "stats": self.arena.stats()}
            return {"ok": False, "reason": "no_contiguous_run",
                    "message": f"申请 {n} 块失败：没有足够长的连续空闲段",
                    "requested": n,
                    "free_blocks": before["free_blocks"],
                    "largest_free_run": before["largest_free_run"],
                    "hole_count": before["free_hole_count"],
                    "fragmentation_rate": before["fragmentation_rate"]}

    def compact(self, note: str, auto: bool = False) -> dict:
        with self.lock:
            out = run_compaction(self.db, self.arena, self.store, note=note, auto=auto)
            return out

    def records(self, limit: int) -> list:
        with self.lock:
            return list_records(self.db, limit)

    def objects(self, prefix: str = "") -> list:
        with self.lock:
            return [m.to_dict() for m in self.store.list(BUCKET, prefix)]

    def object_content(self, key: str) -> bytes:
        with self.lock:
            return self.store.get(BUCKET, key)

    def invariants(self) -> dict:
        with self.lock:
            return self.arena.verify()

    def stress(self, rounds: int, seed: int) -> dict:
        rounds = max(1, min(int(rounds), 100000))
        return run_fixed_stress(nblocks=4096, rounds=rounds, seed=seed,
                                auto_compact=True)


ENGINE: Engine | None = None


class Handler(BaseHTTPRequestHandler):
    server_version = "McCompactServer/1.0"

    def log_message(self, fmt, *args):
        sys.stderr.write("[mc-server] %s - %s\n" % (self.address_string(), fmt % args))

    # -- helpers -------------------------------------------------------
    def _json(self, obj, status: int = 200):
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def _bytes(self, data: bytes, ctype: str, status: int = 200, cache: str = "no-store"):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", cache)
        self.end_headers()
        self.wfile.write(data)

    def _read_json(self) -> dict:
        length = int(self.headers.get("Content-Length", 0) or 0)
        if length <= 0:
            return {}
        if length > 2 * 1024 * 1024:
            raise ValueError("请求体过大")
        raw = self.rfile.read(length)
        return json.loads(raw.decode("utf-8"))

    def _serve_static(self, rel: str):
        if rel == "/" or rel == "":
            rel = "index.html"
        path = os.path.normpath(os.path.join(WEB_DIR, rel))
        if not path.startswith(WEB_DIR + os.sep) or not os.path.isfile(path):
            self._json({"error": "not found", "path": rel}, 404)
            return
        ctype = mimetypes.guess_type(path)[0] or "application/octet-stream"
        if path.endswith(".html"):
            ctype = "text/html; charset=utf-8"
        with open(path, "rb") as f:
            self._bytes(f.read(), ctype, cache="public, max-age=60")

    # -- routing -------------------------------------------------------
    def do_GET(self):
        try:
            parsed = urlparse(self.path)
            path = parsed.path
            q = parse_qs(parsed.query)

            if path in ("/", "/index.html", "/app.js", "/styles.css", "/favicon.ico"):
                if path == "/favicon.ico":
                    self.send_response(204); self.end_headers(); return
                ENGINE.touch_request_memory()
                self._serve_static(path.lstrip("/"))
                return

            if path == "/healthz":
                self._json({"ok": True, "service": "mc-fragmentation-server",
                            "time": _now()})
                return

            if path == "/api/fragmentation":
                ENGINE.touch_request_memory()
                self._json({"ok": True, **ENGINE.fragmentation()})
                return

            if path == "/api/state":
                ENGINE.touch_request_memory()
                self._json({"ok": True, **ENGINE.state_map()})
                return

            if path == "/api/records":
                limit = int(q.get("limit", ["100"])[0])
                self._json({"ok": True, "records": ENGINE.records(limit)})
                return

            if path == "/api/objects":
                prefix = q.get("prefix", [""])[0]
                self._json({"ok": True, "backend": ENGINE.store.backend,
                            "bucket": BUCKET, "objects": ENGINE.objects(prefix)})
                return

            if path == "/api/objects/content":
                key = q.get("key", [""])[0]
                if not key:
                    self._json({"ok": False, "error": "缺少 key"}, 400); return
                data = ENGINE.object_content(key)
                ctype = "application/json; charset=utf-8" if key.endswith(".json") else \
                        mimetypes.guess_type(key)[0] or "application/octet-stream"
                self._bytes(data, ctype)
                return

            if path == "/api/invariants":
                self._json({"ok": True, **ENGINE.invariants()})
                return

            self._json({"ok": False, "error": "unknown route", "path": path}, 404)
        except Exception as e:  # noqa: BLE001
            traceback.print_exc()
            self._json({"ok": False, "error": str(e)}, 500)

    def do_POST(self):
        try:
            path = urlparse(self.path).path
            body = self._read_json()

            if path == "/api/workload":
                seed = int(body.get("seed", 20261209))
                self._json(ENGINE.workload(seed))
                return

            if path == "/api/try-alloc":
                n = int(body.get("n", 0))
                self._json(ENGINE.try_alloc(n))
                return

            if path == "/api/compact":
                note = str(body.get("note", ""))[:500]
                out = ENGINE.compact(note=note, auto=bool(body.get("auto", False)))
                self._json({"ok": bool(out["report"]["ok"]),
                            "run_id": out["run_id"] if "run_id" in out else out["record"]["run_id"],
                            "report": out["report"], "before": out["before"],
                            "after": out["after"], "record": out["record"],
                            "object": out["object"], "doc": out["doc"]})
                return

            if path == "/api/stress":
                rounds = int(body.get("rounds", 10000))
                seed = int(body.get("seed", 424242))
                self._json({"ok": True, "stress": ENGINE.stress(rounds, seed)})
                return

            self._json({"ok": False, "error": "unknown route", "path": path}, 404)
        except Exception as e:  # noqa: BLE001
            traceback.print_exc()
            self._json({"ok": False, "error": str(e)}, 500)


def _now() -> str:
    from datetime import datetime, timezone
    return datetime.now(timezone.utc).isoformat()


def main():
    global ENGINE
    try:
        ENGINE = Engine()
    except LibNotFound as e:
        print(f"[mc-server] 启动失败: {e}", file=sys.stderr)
        sys.exit(2)
    httpd = ThreadingHTTPServer((HOST, PORT), Handler)
    httpd.daemon_threads = True
    print(f"[mc-server] 碎片整理服务已启动: http://{HOST}:{PORT}/")
    print(f"[mc-server] 竞技场 N={NBLOCKS} block_bytes={BLOCK_BYTES} "
          f"auto_compact=True 初始碎片={'是' if INITIAL_FRAGMENT else '否'}")
    print(f"[mc-server] SQLite 压缩表: {DB_PATH} (table=compaction_records)")
    print(f"[mc-server] 对象存储后端: {ENGINE.store.backend} "
          f"bucket={BUCKET} root/endpoint={os.environ.get('MC_OBJECT_ROOT', '(default)') or os.environ.get('MC_S3_ENDPOINT','(local default)')}")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\n[mc-server] 收到中断，退出。")
    finally:
        httpd.server_close()
        ENGINE.arena.close()
        ENGINE.db.close()


if __name__ == "__main__":
    main()
