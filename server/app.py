"""app —— 碎片回收服务端 HTTP 接口 + 前端静态资源托管。

接口一览（前端与集成测试共用）：
  GET    /                        前端仪表盘 (web/index.html)
  GET    /app.js /styles.css      前端资源
  GET    /api/health              健康检查与规模
  GET    /api/fragmentation       当前碎片率 / 段数 / 空闲量 / 段分布
  GET    /api/reclaims            回收表记录（分页，读 SQLite）
  GET    /api/reclaims/<id>       单条回收记录（含对象存储中的清单）
  GET    /api/results/<id>        直接读对象存储里的回收结果清单
  GET    /api/objects             已写入对象
  PUT    /api/objects/<key>       写入路径：原始字节 -> 分配连续块落卷
  DELETE /api/objects/<key>       删除路径：回收块 -> 回收表 -> 对象存储
  POST   /api/write               写入路径：JSON {key, data|data_b64}
  POST   /api/reclaim             显式区间回收 {from,len}
  POST   /api/scenario/trim8      复现 8 连块=1 段 vs 8 分散=8 段
  POST   /api/scenario/story      复现九成误报 vs 一成实际（N=1e6 格局）
"""
from __future__ import annotations

import base64
import json
import sys
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, unquote, urlparse

from .config import ServerConfig
from .engine import Engine, NoSpaceError, ObjectNotFoundError
from .fragcore import FragCoreError

REPO_ROOT = Path(__file__).resolve().parent.parent
WEB_DIR = REPO_ROOT / "web"
STATIC_FILES = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/index.html": ("index.html", "text/html; charset=utf-8"),
    "/app.js": ("app.js", "application/javascript; charset=utf-8"),
    "/styles.css": ("styles.css", "text/css; charset=utf-8"),
}


class FragHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, handler, engine: Engine):
        super().__init__(address, handler)
        self.engine = engine


class Handler(BaseHTTPRequestHandler):
    server_version = "FragReclaim/1.0"

    # ---- 基础设施 ----
    def log_message(self, fmt: str, *args) -> None:  # noqa: A003
        if not self.server.engine.cfg.quiet:
            super().log_message(fmt, *args)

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

    def _read_raw(self) -> bytes:
        length = int(self.headers.get("Content-Length", 0) or 0)
        return self.rfile.read(length) if length > 0 else b""

    @property
    def engine(self) -> Engine:
        return self.server.engine  # type: ignore[attr-defined]

    def _handle_api_error(self, exc: Exception) -> None:
        if isinstance(exc, (ValueError, json.JSONDecodeError)):
            status = 400
        elif isinstance(exc, ObjectNotFoundError):
            status = 404
        elif isinstance(exc, NoSpaceError):
            status = 507
        elif isinstance(exc, FragCoreError):
            status = 500
        else:
            status = 500
            traceback.print_exc(file=sys.stderr)
        self._send_json(status, {"error": str(exc), "type": type(exc).__name__})

    # ---- GET ----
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
                self._send_json(200, self.engine.health())
                return
            if path == "/api/fragmentation":
                self._send_json(200, self.engine.stats())
                return
            if path == "/api/blockmap":
                snap = self.engine.stats(include_runs=True)
                self._send_json(200, {"blocks": snap["blocks"], "runs": snap["runs"]})
                return
            if path == "/api/reclaims":
                limit = int(query.get("limit", ["50"])[0])
                offset = int(query.get("offset", ["0"])[0])
                self._send_json(200, self.engine.list_reclaims(limit, offset))
                return
            if path.startswith("/api/reclaims/"):
                rid = path.rsplit("/", 1)[-1]
                rec = self.engine.get_reclaim(rid)
                if rec is None:
                    self._send_json(404, {"error": f"回收记录不存在: {rid}"})
                else:
                    self._send_json(200, rec)
                return
            if path.startswith("/api/results/"):
                rid = path.rsplit("/", 1)[-1]
                manifest = self.engine.fetch_result_manifest(rid)
                if manifest is None:
                    self._send_json(404, {"error": f"对象存储中无结果: {rid}"})
                else:
                    self._send_json(200, manifest)
                return
            if path == "/api/objects":
                self._send_json(200, {"objects": self.engine.list_objects()})
                return

            if path.startswith("/api/"):
                self._send_json(404, {"error": f"未知接口: {path}"})
                return
            # 非 API 路径：尽量按静态资源处理，否则回首页（便于前端路由）。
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
            self._handle_api_error(e)

    # ---- POST ----
    def do_POST(self) -> None:  # noqa: N802
        try:
            path = unquote(urlparse(self.path).path)
            if path == "/api/write":
                body = self._read_json()
                key = body.get("key")
                if not key:
                    raise ValueError("缺少 key")
                if "data_b64" in body:
                    data = base64.b64decode(body["data_b64"])
                elif "data" in body:
                    data = str(body["data"]).encode("utf-8")
                else:
                    raise ValueError("需要 data（字符串）或 data_b64")
                obj = self.engine.write_object(key, data)
                self._send_json(201, {"ok": True, "object": obj})
                return
            if path == "/api/reclaim":
                body = self._read_json()
                start = int(body.get("from", body.get("from_block", -1)))
                length = int(body.get("len", body.get("block_count", -1)))
                rec = self.engine.reclaim_range(
                    start, length,
                    source=body.get("source", "direct"),
                    note=body.get("note"),
                )
                self._send_json(201, {"ok": True, "reclaim": _public_rec(rec)})
                return
            if path == "/api/scenario/trim8":
                result = self.engine.scenario_trim8()
                result["record"] = _public_rec(result["record"])
                self._send_json(201, result)
                return
            if path == "/api/scenario/story":
                result = self.engine.scenario_story()
                result["record"] = _public_rec(result["record"])
                self._send_json(201, result)
                return
            self._send_json(404, {"error": f"未知接口: {path}"})
        except Exception as e:  # noqa: BLE001
            self._handle_api_error(e)

    # ---- PUT（原始字节写入） ----
    def do_PUT(self) -> None:  # noqa: N802
        try:
            path = unquote(urlparse(self.path).path)
            prefix = "/api/objects/"
            if not path.startswith(prefix):
                self._send_json(404, {"error": f"未知接口: {path}"})
                return
            key = path[len(prefix):]
            data = self._read_raw()
            obj = self.engine.write_object(key, data)
            self._send_json(201, {"ok": True, "object": obj})
        except Exception as e:  # noqa: BLE001
            self._handle_api_error(e)

    # ---- DELETE（删除即回收） ----
    def do_DELETE(self) -> None:  # noqa: N802
        try:
            path = unquote(urlparse(self.path).path)
            prefix = "/api/objects/"
            if not path.startswith(prefix):
                self._send_json(404, {"error": f"未知接口: {path}"})
                return
            key = path[len(prefix):]
            result = self.engine.delete_object(key)
            result["reclaim"] = _public_rec(result["reclaim"])
            self._send_json(200, {"ok": True, **result})
        except Exception as e:  # noqa: BLE001
            self._handle_api_error(e)


def _public_rec(rec: dict) -> dict:
    """去掉内嵌 manifest 大字段，列表/响应保持轻量；清单走 /api/results。"""
    return {k: v for k, v in rec.items() if k not in ("manifest", "manifest_json")}


def create_server(cfg: ServerConfig | None = None) -> FragHTTPServer:
    cfg = cfg or ServerConfig.from_env()
    engine = Engine(cfg)
    httpd = FragHTTPServer((cfg.host, cfg.port), Handler, engine)
    return httpd


def main(argv: list[str] | None = None) -> int:
    import argparse
    parser = argparse.ArgumentParser(description="碎片回收服务端")
    parser.add_argument("--host", default=None)
    parser.add_argument("--port", type=int, default=None)
    parser.add_argument("--blocks", type=int, default=None, help="块数（32..1000000）")
    parser.add_argument("--db", default=None)
    parser.add_argument("--objstore-dir", default=None)
    parser.add_argument("--volume", default=None)
    args = parser.parse_args(argv)

    cfg = ServerConfig.from_env()
    if args.host is not None:
        cfg.host = args.host
    if args.port is not None:
        cfg.port = args.port
    if args.blocks is not None:
        cfg.blocks = args.blocks
    if args.db is not None:
        cfg.db_path = args.db
    if args.objstore_dir is not None:
        cfg.objstore_dir = args.objstore_dir
    if args.volume is not None:
        cfg.volume_path = args.volume

    httpd = create_server(cfg)
    host, port = httpd.server_address[:2]
    print(f"frag-reclaim server listening on http://{host}:{port} "
          f"(blocks={cfg.blocks}, db={cfg.db_path})", flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nshutting down ...", flush=True)
    finally:
        httpd.shutdown()
        httpd.server_close()
        httpd.engine.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
