#!/usr/bin/env python3
"""consread HTTP 接口端到端冒烟（纯标准库）。

由 tests/run_consread_accept.sh 调用，也可单独运行：
    python3 -I tests/consread_api_smoke.py --server build/cr-accept/consread_server \
        --web web

覆盖任务书最后一段的架构约定：服务端读路径按版本一致性读、前端按接口按版本看
（静态页面可取）、版本记录落版本表/版本文件进对象存储（重启后仍可读）。
"""
import argparse
import http.client
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
    finally:
        s.close()


class Client:
    def __init__(self, port):
        self.port = port

    def req(self, method, path, body=None, ctype=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        headers = {}
        payload = None
        if body is not None:
            payload = body if isinstance(body, bytes) else json.dumps(body).encode()
            headers["Content-Type"] = ctype or "application/json"
        conn.request(method, path, body=payload, headers=headers)
        r = conn.getresponse()
        data = r.read()
        conn.close()
        text = data.decode("utf-8", "replace")
        try:
            return r.status, json.loads(text)
        except json.JSONDecodeError:
            return r.status, text


def wait_health(port, proc, logf, deadline=8.0):
    c = Client(port)
    end = time.time() + deadline
    last = None
    while time.time() < end:
        if proc.poll() is not None:
            logf.flush()
            raise RuntimeError(f"server exited early rc={proc.returncode}; log tail:\n"
                               + Path(logf.name).read_text(errors="replace")[-2000:])
        try:
            st, j = c.req("GET", "/api/health")
            if st == 200 and isinstance(j, dict) and j.get("ok") is True:
                return
            last = (st, j)
        except (OSError, http.client.HTTPException) as e:
            last = str(e)
        time.sleep(0.05)
    raise RuntimeError(f"health not ready: {last}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--web", required=True)
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    server = Path(args.server)
    web = Path(args.web)
    if not server.is_absolute():
        server = repo_root / server
    if not web.is_absolute():
        web = repo_root / web
    if not server.exists():
        print(f"SMOKE FAIL: server binary not found: {server}", file=sys.stderr)
        return 2

    data_dir = tempfile.mkdtemp(prefix="cr-api-")
    log_path = Path(data_dir) / "server.log"
    failures = []
    procs = []
    logf = open(log_path, "wb")

    def spawn():
        port = free_port()
        p = subprocess.Popen(
            [str(server), "--port", str(port), "--data-dir", data_dir,
             "--web-dir", str(web)],
            stdout=logf, stderr=subprocess.STDOUT, cwd=str(repo_root))
        procs.append(p)
        wait_health(port, p, logf)
        return port, p

    def check(name, cond, detail=""):
        print(f"[{'PASS' if cond else 'FAIL'}] api-smoke: {name} {detail}")
        if not cond:
            failures.append(name)

    try:
        port, proc = spawn()
        c = Client(port)

        st, j = c.req("GET", "/api/health")
        check("health 200", st == 200 and j.get("service") == "consread", f"st={st} j={j}")

        # 任务书故障原样：v1=100、v2=200 后按 v1 读必须是 100。
        st, j = c.req("PUT", "/api/keys/1/versions/1", {"val": 100})
        check("put k1 v1=100", st == 200 and j.get("val") == 100, f"st={st} j={j}")
        st, j = c.req("PUT", "/api/keys/1/versions/2", {"val": 200})
        check("put k1 v2=200", st == 200 and j.get("val") == 200, f"st={st} j={j}")

        st, j = c.req("GET", "/api/keys/1/versions/1")
        check("BUG REGRESSION: read v1 after v2 written returns 100",
              st == 200 and j.get("val") == 100, f"st={st} j={j}")
        st, j = c.req("GET", "/api/keys/1/versions/2")
        check("read v2 returns 200", st == 200 and j.get("val") == 200, f"st={st} j={j}")

        st, j = c.req("GET", "/api/keys/1/versions/999")
        check("missing version -> 404 version_not_found",
              st == 404 and isinstance(j, dict) and j.get("error") == "version_not_found",
              f"st={st} j={j}")
        st, j = c.req("GET", "/api/keys/404/versions/1")
        check("missing key -> 404", st == 404, f"st={st} j={j}")

        # 裸整数 body 与乱序写入。
        st, _ = c.req("PUT", "/api/keys/9/versions/3", b"30",
                      ctype="text/plain")
        check("raw-int PUT k9 v3=30", st == 200, f"st={st}")
        for ver, val in ((1, 10), (2, 20)):
            st, _ = c.req("PUT", f"/api/keys/9/versions/{ver}",
                          str(val).encode(), ctype="text/plain")
            check(f"raw-int PUT k9 v{ver}={val} (out of order)", st == 200, f"st={st}")
        for ver, val in ((1, 10), (2, 20), (3, 30)):
            st, j = c.req("GET", f"/api/keys/9/versions/{ver}")
            check(f"shuffled k9 v{ver} reads {val}",
                  st == 200 and j.get("val") == val, f"st={st} j={j}")

        st, j = c.req("GET", "/api/keys/1/versions")
        vers = [(x["ver"], x["val"]) for x in j.get("versions", [])] if isinstance(j, dict) else []
        check("history list sorted [(1,100),(2,200)]",
              st == 200 and j.get("total") == 2 and vers == [(1, 100), (2, 200)],
              f"st={st} j={j}")

        # 前端静态资源。
        st, html = c.req("GET", "/")
        check("frontend index.html served",
              st == 200 and isinstance(html, str) and "版本查看台" in html, f"st={st}")
        st, js = c.req("GET", "/app.js")
        check("frontend app.js served",
              st == 200 and isinstance(js, str) and "/api/keys/" in js, f"st={st}")
        st, css = c.req("GET", "/style.css")
        check("frontend style.css served", st == 200 and isinstance(css, str) and "consread" in css,
              f"st={st}")

        # 磁盘分层产物。
        obj = Path(data_dir) / "objects" / "versions" / "key" / "1" / "ver" / "1.bin"
        vt = Path(data_dir) / "version_table.dat"
        check("version object file in object store", obj.is_file() and obj.stat().st_size == 4,
              str(obj))
        check("version table file in database layer", vt.is_file() and vt.stat().st_size > 8,
              str(vt))

        # 重启同一数据目录：版本表重放 + 对象存储，旧版本仍按版本可读。
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        procs.remove(proc)
        logf.close()
        logf = open(log_path, "ab")
        port2, proc2 = spawn()
        c2 = Client(port2)
        for ver, val in ((1, 100), (2, 200)):
            st, j = c2.req("GET", f"/api/keys/1/versions/{ver}")
            check(f"after restart k1 v{ver} still {val}",
                  st == 200 and j.get("val") == val, f"st={st} j={j}")
        st, j = c2.req("GET", "/api/keys/1/versions/999")
        check("after restart missing still 404", st == 404, f"st={st} j={j}")

    except Exception as e:  # noqa: BLE001 - smoke must report and fail
        print(f"SMOKE ERROR: {e}", file=sys.stderr)
        failures.append("exception")
    finally:
        for p in procs:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
        logf.close()
        if not args.keep:
            import shutil
            shutil.rmtree(data_dir, ignore_errors=True)
        else:
            print(f"kept data dir: {data_dir}")

    if failures:
        print(f"API SMOKE FAILED: {len(failures)} check(s): {failures}")
        return 1
    print("API SMOKE ALL PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
