#!/usr/bin/env python3
"""
目录项缓存服务端：把 C 实现的 LRU dcache（build/libdcache.so）通过 ctypes
作为唯一缓存内核对外提供服务：

  GET  /                       前端看板（web/index.html，每条命中次数）
  GET  /api/health             健康检查 / 后端与数据库状态
  GET  /api/dcache/stats       容量、条数、命中/未命中/淘汰、命中率
  GET  /api/dcache/entries     当前缓存快照（MRU->LRU），含每条 hits
  GET  /api/dcache/db/rows     数据库目录缓存表中的行
  POST /api/dcache/lookup      {"name": "..."}                查（计命中）
  POST /api/dcache/add         {"name": "...", "ino": 1}       加入/更新
  POST /api/dcache/resolve    {"path": "/srv/f/f000001.html"} 服务端路径解析
  POST /api/dcache/traffic     {"ops": 20000, "mode": "mixed"} 跑压测流量
  POST /api/dcache/flush      立即把快照镜像到数据库
  POST /api/dcache/reset      清空缓存与目录缓存表

所有对 C 内核的调用都在同一把 RLock 内串行化（C 缓存非线程安全）。
持久化由后台线程每 2 秒做一次整表镜像，SIGTERM/SIGINT 时再刷一次。
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import random
import signal
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dcache_db import DcacheDB, now_iso  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
WEB_INDEX = ROOT / "web" / "index.html"
LIB_PATH = ROOT / "build" / "libdcache.so"
FLUSH_INTERVAL_S = 2.0


# ---------------------------------------------------------------- ctypes ABI
class DCRow(ctypes.Structure):
    # 与 include/dcache.h 的 dc_row_t 一致：ptr(8) + int(4) + 填充(4) + u64(8) = 24
    _fields_ = [("name", ctypes.c_char_p),
                ("ino", ctypes.c_int),
                ("hits", ctypes.c_uint64)]


class DCStats(ctypes.Structure):
    _fields_ = [("lookups", ctypes.c_uint64),
                ("hits", ctypes.c_uint64),
                ("misses", ctypes.c_uint64),
                ("adds", ctypes.c_uint64),
                ("inserts", ctypes.c_uint64),
                ("updates", ctypes.c_uint64),
                ("evictions", ctypes.c_uint64),
                ("size", ctypes.c_uint32),
                ("capacity", ctypes.c_uint32)]


class DcacheCore:
    """libdcache.so 的薄封装；所有方法线程安全（内部锁）。"""

    def __init__(self, cap: int, lib_path: Path = LIB_PATH):
        if not lib_path.exists():
            print(f"[server] {lib_path} 不存在，先执行 make lib ...", flush=True)
            subprocess.run(["make", "-C", str(ROOT), "lib"], check=True)
        self.lib = ctypes.CDLL(str(lib_path))
        self._bind()
        if ctypes.sizeof(DCRow) != 24:
            raise RuntimeError(f"dc_row_t ABI 尺寸异常: {ctypes.sizeof(DCRow)} != 24")
        self.handle = self.lib.dc_create(ctypes.c_uint32(cap))
        if not self.handle:
            raise RuntimeError(f"dc_create({cap}) 失败")
        self.tree = self.lib.dpath_tree_new()
        if not self.tree:
            raise RuntimeError("dpath_tree_new() 失败")
        self.lock = threading.RLock()
        n = int(self.lib.dpath_path_count(self.tree))
        self.paths = [self.lib.dpath_path_at(self.tree, i).decode() for i in range(n)]
        self.hot_paths = [p for p in self.paths if p.startswith("/srv/f/f")][:64]
        if not self.hot_paths:
            self.hot_paths = self.paths[:64]

    def _bind(self) -> None:
        L = self.lib
        L.dc_create.restype = ctypes.c_void_p
        L.dc_create.argtypes = [ctypes.c_uint32]
        L.dc_free.argtypes = [ctypes.c_void_p]
        L.dc_lookup.restype = ctypes.c_int
        L.dc_lookup.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int)]
        L.dc_add.restype = ctypes.c_int
        L.dc_add.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
        L.dc_restore.restype = ctypes.c_int
        L.dc_restore.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_uint64]
        L.dc_reset.argtypes = [ctypes.c_void_p]
        L.dc_capacity.restype = ctypes.c_uint32
        L.dc_capacity.argtypes = [ctypes.c_void_p]
        L.dc_get_stats.argtypes = [ctypes.c_void_p, ctypes.POINTER(DCStats)]
        L.dc_snapshot.restype = ctypes.c_uint32
        L.dc_snapshot.argtypes = [ctypes.c_void_p, ctypes.POINTER(DCRow), ctypes.c_uint32]
        L.dpath_tree_new.restype = ctypes.c_void_p
        L.dpath_tree_free.argtypes = [ctypes.c_void_p]
        L.dpath_path_count.restype = ctypes.c_size_t
        L.dpath_path_count.argtypes = [ctypes.c_void_p]
        L.dpath_path_at.restype = ctypes.c_char_p
        L.dpath_path_at.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        L.dpath_resolve.restype = ctypes.c_int
        L.dpath_resolve.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                    ctypes.c_char_p, ctypes.POINTER(ctypes.c_int)]

    def close(self) -> None:
        with self.lock:
            self.lib.dpath_tree_free(self.tree)
            self.lib.dc_free(self.handle)

    # -- 基本操作 -------------------------------------------------------------
    def lookup(self, name: str) -> tuple[bool, int]:
        ino = ctypes.c_int(-1)
        with self.lock:
            hit = self.lib.dc_lookup(self.handle, name.encode(), ctypes.byref(ino))
        return bool(hit), int(ino.value)

    def add(self, name: str, ino: int) -> bool:
        with self.lock:
            inserted = self.lib.dc_add(self.handle, name.encode(), ctypes.c_int(int(ino)))
        return inserted == 1

    def restore(self, name: str, ino: int, hits: int) -> None:
        with self.lock:
            self.lib.dc_restore(self.handle, name.encode(), ctypes.c_int(int(ino)),
                                 ctypes.c_uint64(max(0, hits)))

    def reset(self) -> None:
        with self.lock:
            self.lib.dc_reset(self.handle)

    def stats(self) -> dict:
        st = DCStats()
        with self.lock:
            self.lib.dc_get_stats(self.handle, ctypes.byref(st))
        lookups = int(st.lookups)
        return {
            "lookups": int(st.lookups), "hits": int(st.hits), "misses": int(st.misses),
            "adds": int(st.adds), "inserts": int(st.inserts), "updates": int(st.updates),
            "evictions": int(st.evictions), "size": int(st.size), "capacity": int(st.capacity),
            "hit_rate": (int(st.hits) / lookups) if lookups else 0.0,
        }

    def snapshot(self, limit: int | None = None) -> list[dict]:
        with self.lock:
            cap = int(self.lib.dc_capacity(self.handle))
            max_rows = cap if limit is None else min(int(limit), cap)
            arr = (DCRow * max(1, max_rows))()
            n = int(self.lib.dc_snapshot(self.handle, arr, ctypes.c_uint32(max_rows)))
            return [{"rank": i, "name": arr[i].name.decode(errors="replace"),
                     "ino": int(arr[i].ino), "hits": int(arr[i].hits)} for i in range(n)]

    def resolve_path(self, path: str) -> tuple[int, int]:
        ino = ctypes.c_int(-1)
        with self.lock:
            rc = self.lib.dpath_resolve(self.handle, self.tree, path.encode(), ctypes.byref(ino))
        return int(rc), int(ino.value)

    # -- 流量 -----------------------------------------------------------------
    def run_traffic(self, ops: int, mode: str = "mixed", seed: int = 20261210) -> dict:
        rng = random.Random(seed)
        before = self.stats()
        stream_seq = 0
        hot = self.hot_paths
        all_paths = self.paths
        with self.lock:
            for _ in range(ops):
                r = rng.random()
                if mode == "paths":
                    p = all_paths[rng.randrange(len(all_paths))]
                    ino = ctypes.c_int(-1)
                    self.lib.dpath_resolve(self.handle, self.tree, p.encode(), ctypes.byref(ino))
                elif r < 0.70:
                    p = hot[rng.randrange(len(hot))]
                    ino = ctypes.c_int(-1)
                    self.lib.dpath_resolve(self.handle, self.tree, p.encode(), ctypes.byref(ino))
                elif r < 0.90:
                    p = all_paths[rng.randrange(len(all_paths))]
                    ino = ctypes.c_int(-1)
                    self.lib.dpath_resolve(self.handle, self.tree, p.encode(), ctypes.byref(ino))
                else:
                    key = f"/traffic/stream/{stream_seq:08d}"
                    stream_seq += 1
                    self.lib.dc_add(self.handle, key.encode(), stream_seq & 0x7fffffff)
        after = self.stats()
        dl = after["lookups"] - before["lookups"]
        dh = after["hits"] - before["hits"]
        return {"ops": ops, "mode": mode,
                "lookup_delta": dl, "hit_delta": dh,
                "hit_rate_delta": (dh / dl) if dl else 0.0,
                "stats": after}


# ---------------------------------------------------------------- HTTP 服务
class Handler(BaseHTTPRequestHandler):
    server_version = "DcacheLab/1.0"

    def log_message(self, fmt: str, *args) -> None:
        print(f"[http] {self.address_string()} {fmt % args}", flush=True)

    def _json(self, obj: dict, status: int = 200) -> None:
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _body_json(self) -> dict:
        length = int(self.headers.get("Content-Length", 0) or 0)
        if length <= 0:
            return {}
        raw = self.rfile.read(min(length, 1 << 20))
        try:
            data = json.loads(raw.decode("utf-8"))
            return data if isinstance(data, dict) else {}
        except (json.JSONDecodeError, UnicodeDecodeError):
            return {}

    def do_GET(self) -> None:
        path = self.path.split("?", 1)[0]
        core: DcacheCore = self.server.core  # type: ignore[attr-defined]
        db: DcacheDB = self.server.db        # type: ignore[attr-defined]
        started: float = self.server.started_at  # type: ignore[attr-defined]

        if path in ("/", "/index.html"):
            try:
                html = WEB_INDEX.read_bytes()
            except OSError:
                self._json({"error": "web/index.html missing"}, 500)
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(html)))
            self.end_headers()
            self.wfile.write(html)
            return
        if path == "/favicon.ico":
            self.send_response(204)
            self.end_headers()
            return

        if path == "/api/health":
            self._json({"ok": True, "service": "dcache-server", "time": now_iso(),
                        "uptime_s": round(time.time() - started, 1),
                        "cache_capacity": core.stats()["capacity"],
                        "db_backend": db.backend, "db_path": db.path,
                        "db_rows": db.table_rows(), "tree_paths": len(core.paths)})
            return
        if path == "/api/dcache/stats":
            st = core.stats()
            st["uptime_s"] = round(time.time() - started, 1)
            st["db_backend"] = db.backend
            st["db_rows"] = db.table_rows()
            st["tree_paths"] = len(core.paths)
            self._json(st)
            return
        if path == "/api/dcache/entries":
            q = self.path.split("?", 1)[1] if "?" in self.path else ""
            limit = 500
            for kv in q.split("&"):
                if kv.startswith("limit="):
                    try: limit = max(1, min(20000, int(kv[6:])))
                    except ValueError: pass
            self._json({"entries": core.snapshot(limit), "generated_at": now_iso()})
            return
        if path == "/api/dcache/db/rows":
            self._json({"rows": db.list_entries(limit=1000, sort="lru"),
                        "backend": db.backend, "path": db.path})
            return
        self._json({"error": "not found", "path": path}, 404)

    def do_POST(self) -> None:
        path = self.path.split("?", 1)[0]
        core: DcacheCore = self.server.core  # type: ignore[attr-defined]
        db: DcacheDB = self.server.db        # type: ignore[attr-defined]
        flush_now = self.server.flush_now    # type: ignore[attr-defined]
        body = self._body_json()

        if path == "/api/dcache/lookup":
            name = str(body.get("name", ""))
            if not name:
                self._json({"error": "name required"}, 400); return
            hit, ino = core.lookup(name)
            self._json({"name": name, "hit": hit, "ino": ino})
            return
        if path == "/api/dcache/add":
            name = str(body.get("name", ""))
            if not name:
                self._json({"error": "name required"}, 400); return
            ino = int(body.get("ino", 0))
            inserted = core.add(name, ino)
            self._json({"name": name, "ino": ino, "inserted": inserted})
            return
        if path == "/api/dcache/resolve":
            p = str(body.get("path", ""))
            if not p.startswith("/"):
                self._json({"error": "path must be absolute"}, 400); return
            rc, ino = core.resolve_path(p)
            self._json({"path": p, "result": {1: "cache_hit", 0: "resolved_and_cached",
                                              -1: "enoent"}.get(rc, "error"),
                        "rc": rc, "ino": ino})
            return
        if path == "/api/dcache/traffic":
            ops = int(body.get("ops", 20000))
            ops = max(1, min(ops, 200000))
            mode = str(body.get("mode", "mixed"))
            if mode not in ("mixed", "paths"):
                mode = "mixed"
            result = core.run_traffic(ops, mode)
            flush_now()
            self._json(result)
            return
        if path == "/api/dcache/flush":
            n = flush_now()
            self._json({"flushed": n, "db_rows": db.table_rows()})
            return
        if path == "/api/dcache/reset":
            core.reset()
            db.clear()
            self._json({"ok": True})
            return
        self._json({"error": "not found", "path": path}, 404)


def build_server(host: str, port: int, cap: int, db: DcacheDB) -> ThreadingHTTPServer:
    core = DcacheCore(cap)
    httpd = ThreadingHTTPServer((host, port), Handler)
    httpd.daemon_threads = True
    httpd.core = core
    httpd.db = db
    httpd.started_at = time.time()

    def flush_now() -> int:
        rows = [(e["name"], e["ino"], e["hits"]) for e in core.snapshot()]
        st = core.stats()
        meta = {k: str(v) for k, v in st.items() if isinstance(v, (int, float))}
        meta.update({"flushed_at": now_iso(), "capacity_configured": str(cap)})
        return db.mirror(rows, meta)

    httpd.flush_now = flush_now
    return httpd


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default=os.environ.get("DCACHE_HOST", "127.0.0.1"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("DCACHE_PORT", "18080")))
    ap.add_argument("--cap", type=int, default=int(os.environ.get("DC_CAP", "2048")))
    ap.add_argument("--db", default=os.environ.get("DCACHE_SQLITE_PATH"))
    ap.add_argument("--no-warmup", action="store_true")
    args = ap.parse_args()

    db = DcacheDB(sqlite_path=args.db)
    print(f"[server] database backend={db.backend} path={db.path}", flush=True)
    httpd = build_server(args.host, args.port, args.cap, db)
    core: DcacheCore = httpd.core

    # 从目录缓存表暖启动（恢复历史命中次数），再跑一小段启动流量让看板有数据
    restored = 0
    for key, ino, hits in db.load_for_restore(limit=args.cap):
        core.restore(key, ino, hits)
        restored += 1
    print(f"[server] warm-restored {restored} rows from dcache_entry", flush=True)
    if not args.no_warmup:
        w = core.run_traffic(20000, "mixed", seed=42)
        print(f"[server] warmup traffic: ops=20000 delta_hit_rate={w['hit_rate_delta']:.4f} "
              f"size={w['stats']['size']} evictions={w['stats']['evictions']}", flush=True)
    httpd.flush_now()

    stop = threading.Event()

    def flusher_loop() -> None:
        while not stop.wait(FLUSH_INTERVAL_S):
            try:
                httpd.flush_now()
            except Exception as exc:  # 落库失败不应拖垮服务
                print(f"[server] flush error: {exc!r}", flush=True)

    ft = threading.Thread(target=flusher_loop, name="dcache-db-flush", daemon=True)
    ft.start()

    def handle_signal(signum, frame):  # noqa: ARG001
        print(f"[server] signal {signum}, shutting down ...", flush=True)
        threading.Thread(target=httpd.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, handle_signal)
    signal.signal(signal.SIGINT, handle_signal)

    print(f"[server] dcache dashboard on http://{args.host}:{args.port}/ "
          f"(cap={args.cap}, tree_paths={len(core.paths)})", flush=True)
    try:
        httpd.serve_forever(poll_interval=0.5)
    finally:
        stop.set()
        try:
            n = httpd.flush_now()
            print(f"[server] final flush: {n} rows", flush=True)
        except Exception as exc:
            print(f"[server] final flush error: {exc!r}", flush=True)
        ft.join(timeout=3)
        httpd.server_close()
        db.close()
        core.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
