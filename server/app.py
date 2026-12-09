"""app —— 事务冲突服务端 HTTP 接口 + 前端静态资源托管（stdlib）。

接口一览（前端与 tests_py 共用）：
  GET  /                            前端仪表盘 (web/index.html)
  GET  /app.js /styles.css         前端资源
  GET  /api/health                 健康检查 / 核心与对象存储后端
  GET  /api/stats                  事务/写入/冲突/自写计数与状态分布
  GET  /api/txns                   事务表（?status=&limit=）
  POST /api/txns                   新建事务 {client_txid?, note?}
  GET  /api/txns/<id>              事务详情（写入、冲突、提交日志坐标）
  POST /api/txns/<id>/write        服务端写入路径：{key, value} -> 当场冲突判定
  POST /api/txns/<id>/commit       提交：门禁 + 事务表 + 提交日志进对象存储
  POST /api/txns/<id>/abort        中止
  GET  /api/conflicts              冲突记录表
  GET  /api/commit-logs             对象存储提交日志坐标
  GET  /api/keys                   键登记表
  GET  /api/results/<txn_id>      回读对象存储中的提交清单并校验 sha256
  POST /api/scenario/stress        一万事务压测复现与预言机对账 {n?, seed?}
"""
from __future__ import annotations

import json
import sys
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, unquote, urlparse

from .config import ServerConfig
from .service import (
    ConflictError,
    TransactionService,
    TxnNotFound,
    TxnStateError,
)
from .txncore import TxnCoreError

REPO_ROOT = Path(__file__).resolve().parent.parent
WEB_DIR = REPO_ROOT / "web"
STATIC_FILES = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/index.html": ("index.html", "text/html; charset=utf-8"),
    "/app.js": ("app.js", "application/javascript; charset=utf-8"),
    "/styles.css": ("styles.css", "text/css; charset=utf-8"),
}


class TxnHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, handler, service: TransactionService):
        super().__init__(address, handler)
        self.service = service


class Handler(BaseHTTPRequestHandler):
    server_version = "TxnConflict/1.0"

    def log_message(self, fmt: str, *args) -> None:  # noqa: A003
        if not self.server.service.cfg.quiet:  # type: ignore[attr-defined]
            super().log_message(fmt, *args)

    @property
    def service(self) -> TransactionService:
        return self.server.service  # type: ignore[attr-defined]

    # ---------------- 基础设施 ----------------
    def _send_json(self, status: int, obj: dict | list) -> None:
        body = json.dumps(obj, ensure_ascii=False, default=str).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _send_static(self, rel: str, ctype: str) -> None:
        path = (WEB_DIR / rel).resolve()
        try:
            path.relative_to(WEB_DIR.resolve())
        except ValueError:
            self._send_json(403, {"error": "forbidden"})
            return
        if not path.is_file():
            self._send_json(404, {"error": "static asset not found", "path": rel})
            return
        body = path.read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _read_json(self) -> dict:
        length = int(self.headers.get("Content-Length", 0) or 0)
        raw = self.rfile.read(length) if length > 0 else b""
        if not raw:
            return {}
        try:
            obj = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as e:
            raise ValueError(f"请求体不是合法 JSON: {e}")
        if not isinstance(obj, dict):
            raise ValueError("JSON 请求体必须是对象")
        return obj

    def _handle_error(self, exc: Exception) -> None:
        if isinstance(exc, ConflictError):
            self._send_json(409, exc.payload)
            return
        if isinstance(exc, TxnNotFound):
            self._send_json(404, {"error": str(exc), "type": type(exc).__name__})
            return
        if isinstance(exc, (TxnStateError, ValueError)):
            self._send_json(400, {"error": str(exc), "type": type(exc).__name__})
            return
        if isinstance(exc, TxnCoreError):
            self._send_json(500, {"error": str(exc), "type": "TxnCoreError"})
            return
        traceback.print_exc(file=sys.stderr)
        self._send_json(500, {"error": str(exc), "type": type(exc).__name__})

    # ---------------- GET ----------------
    def do_GET(self) -> None:  # noqa: N802
        try:
            parsed = urlparse(self.path)
            path = unquote(parsed.path)
            query = parse_qs(parsed.query)

            if path in STATIC_FILES:
                rel, ctype = STATIC_FILES[path]
                self._send_static(rel, ctype)
                return
            if path == "/favicon.ico":
                self.send_response(204)
                self.end_headers()
                return

            if path == "/api/health":
                self._send_json(200, self.service.health())
                return
            if path == "/api/stats":
                self._send_json(200, self.service.stats())
                return
            if path == "/api/txns":
                status = query.get("status", [None])[0]
                limit = int(query.get("limit", ["200"])[0])
                self._send_json(200, {"txns": self.service.list_txns(status, limit)})
                return
            if path == "/api/conflicts":
                limit = int(query.get("limit", ["100"])[0])
                self._send_json(200, {"conflicts": self.service.list_conflicts(limit)})
                return
            if path == "/api/commit-logs":
                limit = int(query.get("limit", ["50"])[0])
                self._send_json(200, {"logs": self.service.list_commit_logs(limit)})
                return
            if path == "/api/keys":
                limit = int(query.get("limit", ["200"])[0])
                self._send_json(200, {"keys": self.service.list_keys(limit)})
                return

            if path.startswith("/api/txns/"):
                rest = path[len("/api/txns/"):]
                parts = [p for p in rest.split("/") if p]
                if len(parts) == 1 and parts[0].isdigit():
                    detail = self.service.get_txn_detail(int(parts[0]))
                    if detail is None:
                        self._send_json(404, {"error": f"事务不存在: {parts[0]}"})
                    else:
                        self._send_json(200, detail)
                    return
            if path.startswith("/api/results/"):
                txn_s = path[len("/api/results/"):].strip("/")
                if txn_s.isdigit():
                    try:
                        manifest = self.service.fetch_commit_manifest(int(txn_s))
                    except TxnNotFound as e:
                        self._send_json(404, {"error": str(e)})
                    else:
                        self._send_json(200, manifest)
                    return

            if path.startswith("/api/"):
                self._send_json(404, {"error": f"未知接口: {path}"})
                return

            # 其它非 API 路径：存在的静态文件直接返回，否则回首页。
            candidate = path.lstrip("/")
            if "/" not in candidate and (WEB_DIR / candidate).is_file():
                ctype = "application/octet-stream"
                if candidate.endswith(".js"):
                    ctype = "application/javascript; charset=utf-8"
                elif candidate.endswith(".css"):
                    ctype = "text/css; charset=utf-8"
                self._send_static(candidate, ctype)
            else:
                self._send_static("index.html", "text/html; charset=utf-8")
        except Exception as e:  # noqa: BLE001
            self._handle_error(e)

    # ---------------- POST ----------------
    def do_POST(self) -> None:  # noqa: N802
        try:
            path = unquote(urlparse(self.path).path)

            if path == "/api/txns":
                body = self._read_json()
                txn = self.service.begin(
                    client_txid=body.get("client_txid"),
                    note=body.get("note"),
                )
                self._send_json(201, {"ok": True, "txn": txn})
                return

            if path == "/api/scenario/stress":
                body = self._read_json()
                n = int(body.get("n", 1000))
                seed = int(body.get("seed", 20261210))
                report = self.service.run_stress(n=n, seed=seed)
                self._send_json(200, report)
                return

            prefix = "/api/txns/"
            if path.startswith(prefix):
                rest = path[len(prefix):]
                parts = [p for p in rest.split("/") if p]
                if len(parts) == 2 and parts[0].isdigit():
                    txn_id = int(parts[0])
                    action = parts[1]
                    if action == "write":
                        body = self._read_json()
                        key = body.get("key")
                        if not key:
                            raise ValueError("缺少 key")
                        result = self.service.write(
                            txn_id, str(key), body.get("value"))
                        self._send_json(200, result)
                        return
                    if action == "commit":
                        result = self.service.commit(txn_id)
                        self._send_json(200, result)
                        return
                    if action == "abort":
                        result = self.service.abort(txn_id)
                        self._send_json(200, result)
                        return
                self._send_json(404, {"error": f"未知事务操作: {path}"})
                return

            self._send_json(404, {"error": f"未知接口: {path}"})
        except Exception as e:  # noqa: BLE001
            self._handle_error(e)


def create_server(cfg: ServerConfig | None = None) -> TxnHTTPServer:
    cfg = cfg or ServerConfig()
    service = TransactionService(cfg)
    return TxnHTTPServer((cfg.host, cfg.port), Handler, service)


def main(argv: list[str] | None = None) -> int:
    import argparse
    parser = argparse.ArgumentParser(description="事务冲突检测服务端")
    parser.add_argument("--host", default=None)
    parser.add_argument("--port", type=int, default=None)
    parser.add_argument("--db", default=None, help="SQLite 事务库路径")
    parser.add_argument("--data-dir", default=None, help="数据目录（DB+对象存储）")
    parser.add_argument("--objstore-dir", default=None)
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)

    cfg = ServerConfig()
    if args.host is not None:
        cfg.host = args.host
    if args.port is not None:
        cfg.port = args.port
    if args.data_dir is not None:
        cfg.data_dir = Path(args.data_dir)
        cfg.db_path = str(cfg.data_dir / "txnserver.db")
        cfg.objstore_dir = str(cfg.data_dir / "objstore")
    if args.db is not None:
        cfg.db_path = args.db
    if args.objstore_dir is not None:
        cfg.objstore_dir = args.objstore_dir
    if args.quiet:
        cfg.quiet = True

    httpd = create_server(cfg)
    host, port = httpd.server_address[:2]
    print(f"txn-conflict server listening on http://{host}:{port} "
          f"(db={cfg.db_path}, objstore={cfg.objstore_dir}, "
          f"backend={httpd.service.store.scheme})", flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nshutting down ...", flush=True)
    finally:
        httpd.shutdown()
        httpd.server_close()
        httpd.service.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
