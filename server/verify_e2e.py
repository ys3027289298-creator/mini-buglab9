#!/usr/bin/env python3
"""
verify_e2e.py —— 写放大服务端全链路验收（无外部依赖）

在进程内启动 server/wa_server.py 的真实 HTTP 服务（随机端口，真实 C 共享库、
真实 SQLite、真实本地对象存储、真实数据文件），然后逐条核对题面最后一段的
系统要求与数值口径：

  1. /api/health 与前端页面可访问；
  2. 逻辑量为 0 的批次：ratio=0、has_traffic=false、接口不崩；
  3. 块大小 512B..1MiB 十二档扫描：每档物理=模型值、ratio=phys/logical、
     十二档严格递减；
  4. 逻辑量 0..1MiB 边界档经 API 逐档不崩且比值正确；
  5. 一万次 512B 写入的压测批：计数 5,120,000 / 15,360,000 / 3.0，
     并用 os.stat 对数据文件做独立前后差值核对；
  6. SQLite wa_batch_stats 里每批一行，存的 ratio 与两个计数一致；
  7. 每批原始逐次计数 JSON 进对象存储，/api/raw/<batch> 可取回，
     磁盘对象与 sha256 元数据一致，万次批含 10000 条原始记录；
  8. /api/batches 按批返回放大比，前端 HTML 含图表与接口接线。

结果同时打印并写入 artifacts/acceptance/record_6_server_e2e.txt；
任一核对失败则退出码 1。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import sqlite3
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

import wa_server  # noqa: E402
from wa_core import WaCore, GEARS  # noqa: E402

CHECKS: list[tuple[bool, str]] = []
LINES: list[str] = []


def record(ok: bool, msg: str) -> None:
    CHECKS.append((ok, msg))
    line = f"[{'PASS' if ok else 'FAIL'}] {msg}"
    LINES.append(line)
    print(line, flush=True)


def http(method: str, base: str, path: str, body: dict | None = None,
         raw: bool = False):
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(base + path, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=60) as resp:
            payload = resp.read()
            status = resp.status
            ctype = resp.headers.get("Content-Type", "")
    except urllib.error.HTTPError as exc:
        payload = exc.read()
        status = exc.code
        ctype = exc.headers.get("Content-Type", "") if exc.headers else ""
    if raw:
        return status, payload, ctype
    try:
        return status, json.loads(payload.decode("utf-8"))
    except Exception:
        return status, payload.decode("utf-8", errors="replace")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--home", default=str(REPO / "build" / "wa-e2e-home"))
    ap.add_argument("--record", default=str(REPO / "artifacts" / "acceptance"
                                            / "record_6_server_e2e.txt"))
    args = ap.parse_args()
    home = Path(args.home)
    if home.exists():
        # 干净起点：删掉旧的运行态（数据/db/对象），保留目录。
        import shutil
        shutil.rmtree(home, ignore_errors=True)
    home.mkdir(parents=True, exist_ok=True)

    t0 = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    LINES.append(f"# record_6_server_e2e generated={t0}")
    LINES.append(f"# python={sys.version.split()[0]} home={home}")

    core = WaCore()
    httpd, service = wa_server.build_server(home, "127.0.0.1", 0, core=core)
    import threading
    th = threading.Thread(target=httpd.serve_forever, daemon=True)
    th.start()
    port = httpd.server_address[1]
    base = f"http://127.0.0.1:{port}"
    LINES.append(f"# server base={base} data={service.data_path} db={service.db_path}")

    stress_batch_id = None
    try:
        # ---- 1. 健康与前端 ----
        st, health = http("GET", base, "/api/health")
        record(st == 200 and health.get("ok") is True and health.get("gears") == GEARS,
               f"GET /api/health 200 且十二档齿轮一致（status={st}）")

        st, html, ctype = http("GET", base, "/", raw=True)
        html_text = html.decode("utf-8", errors="replace")
        record(st == 200 and "text/html" in ctype and "写放大监控" in html_text
               and "/api/batches" in html_text and "运行块大小扫描" in html_text
               and "<svg" in html_text,
               f"前端 / 返回单页 HTML，含标题/接口/扫描按钮/SVG 图表（{len(html)} 字节）")

        # ---- 2. 零逻辑批次 ----
        st, zero = http("POST", base, "/api/batches",
                        {"block_size": 4096, "logical_bytes": 0, "note": "zero-logical"})
        record(st == 201 and zero.get("amp_ratio") == 0.0
               and zero.get("has_traffic") is False
               and zero.get("logical_bytes") == 0 and zero.get("physical_bytes") == 0,
               f"零逻辑批次不崩且 ratio=0/has_traffic=false（status={st}, "
               f"ratio={zero.get('amp_ratio') if isinstance(zero, dict) else zero}）")

        # ---- 3. 块大小十二档扫描 ----
        st, sweep = http("POST", base, "/api/sweep", {"writes_per_gear": 8})
        ok_sweep = st == 201 and sweep.get("monotonic_decreasing") is True
        ratios = sweep.get("ratios", []) if isinstance(sweep, dict) else []
        for i, B in enumerate(GEARS):
            expect_r = (B + wa_server.WA_COMMIT_BYTES) / B
            got_r = ratios[i] if i < len(ratios) else None
            batch = sweep["batches"][i] if isinstance(sweep, dict) and i < len(sweep.get("batches", [])) else {}
            expect_phys = 8 * (B + wa_server.WA_COMMIT_BYTES)
            if got_r is None or abs(got_r - expect_r) > 1e-9 \
                    or batch.get("physical_bytes") != expect_phys \
                    or batch.get("logical_bytes") != 8 * B:
                ok_sweep = False
                LINES.append(f"  gear B={B}: got ratio={got_r} expect={expect_r:.9f} "
                             f"phys={batch.get('physical_bytes')} expect={expect_phys}")
        record(ok_sweep and len(GEARS) == 12 and len(ratios) == 12,
               "块扫描 512B..1MiB 十二档：每档 phys=8*(B+1024)、ratio=phys/logical，"
               "且严格递减（" + ", ".join(f"{r:.4f}" for r in ratios) + "）")
        if ratios:
            record(abs(ratios[0] - 3.0) < 1e-9 and ratios[-1] < 1.002,
                   f"首档 512B ratio={ratios[0]:.6f}≈3.0，末档 1MiB ratio={ratios[-1]:.6f}≈1")

        # ---- 4. 逻辑量 0..1MiB 边界逐档 ----
        logical_points = [0, 1, 2, 511, 512, 513, 4095, 4096, 4097,
                          65535, 65536, 65537, 262143, 262144, 262145,
                          1048575, 1048576]
        logical_ok = True
        for L in logical_points:
            st, b = http("POST", base, "/api/batches",
                         {"block_size": 4096, "logical_bytes": L, "note": "logical-sweep"})
            if st != 201 or not isinstance(b, dict):
                logical_ok = False
                LINES.append(f"  logical L={L}: HTTP {st} {str(b)[:200]}")
                continue
            expect_p = core.physical_for(L, 4096)
            expect_r = core.ratio_of(L, expect_p)
            if b["physical_bytes"] != expect_p or abs(b["amp_ratio"] - expect_r) > 1e-12:
                logical_ok = False
                LINES.append(f"  logical L={L}: phys={b['physical_bytes']} expect={expect_p} "
                             f"ratio={b['amp_ratio']} expect={expect_r}")
        record(logical_ok, f"逻辑量 {len(logical_points)} 个档位（0..1MiB 含边界奇数）"
                           "经 HTTP 逐档写入不崩且计数/比值正确")

        # 独立文件差值核对：一次 100 写 ×512 的批次前后 stat 数据文件。
        data_file = service.data_path
        size_before = os.stat(data_file).st_size
        st, probe = http("POST", base, "/api/batches",
                         {"block_size": 512, "write_len": 512, "write_count": 100,
                          "note": "disk-delta-probe"})
        size_after = os.stat(data_file).st_size
        delta = size_after - size_before
        record(st == 201 and delta == probe.get("disk_appended_bytes") == 100 * 1536
               == probe.get("physical_bytes"),
               f"独立 stat 差值核对：100×512 批文件增量={delta}，"
               f"响应 disk_appended={probe.get('disk_appended_bytes')}，计数 phys="
               f"{probe.get('physical_bytes')}（期望 153600）")

        # ---- 5. 一万次压测 + 独立盘测 ----
        size_before = os.stat(data_file).st_size
        t_wall0 = time.time()
        st, stress = http("POST", base, "/api/stress",
                          {"block_size": 512, "write_len": 512, "write_count": 10000})
        wall = time.time() - t_wall0
        size_after = os.stat(data_file).st_size
        stress_delta = size_after - size_before
        stress_batch_id = stress.get("batch_id") if isinstance(stress, dict) else None
        record(st == 201 and stress.get("write_count") == 10000
               and stress.get("logical_bytes") == 5_120_000
               and stress.get("physical_bytes") == 15_360_000
               and stress.get("disk_appended_bytes") == 15_360_000
               and abs(stress.get("amp_ratio", 0) - 3.0) < 1e-9,
               f"万次压测批 {stress_batch_id}：logical=5,120,000 phys=15,360,000 "
               f"ratio={stress.get('amp_ratio')}（HTTP 耗时 {wall:.2f}s）")
        record(stress_delta == 15_360_000,
               f"压测前后独立 stat 数据文件差值={stress_delta} 字节，与物理计数一致"
               "（盘上实测相符）")

        # ---- 6. SQLite 统计表 ----
        conn = sqlite3.connect(str(service.db_path))
        conn.row_factory = sqlite3.Row
        tables = {r[0] for r in conn.execute(
            "SELECT name FROM sqlite_master WHERE type='table'")}
        n_rows = conn.execute("SELECT COUNT(*) FROM wa_batch_stats").fetchone()[0]
        srow = conn.execute("SELECT * FROM wa_batch_stats WHERE batch_id=?",
                            (stress_batch_id,)).fetchone()
        s_ratio_calc = srow["physical_bytes"] / srow["logical_bytes"]
        zero_row = conn.execute(
            "SELECT * FROM wa_batch_stats WHERE note='zero-logical' LIMIT 1").fetchone()
        sweep_rows = conn.execute(
            "SELECT block_size, amp_ratio, physical_bytes, logical_bytes "
            "FROM wa_batch_stats WHERE note LIKE 'block-sweep:%' ORDER BY block_size"
        ).fetchall()
        db_ok = ("wa_batch_stats" in tables and srow is not None
                 and abs(srow["amp_ratio"] - s_ratio_calc) < 1e-12
                 and srow["raw_object_key"].startswith("raw/")
                 and zero_row["amp_ratio"] == 0.0 and zero_row["has_traffic"] == 0
                 and len(sweep_rows) == 12
                 and all(abs(r["amp_ratio"] - r["physical_bytes"] / r["logical_bytes"]) < 1e-12
                         for r in sweep_rows))
        record(db_ok, f"SQLite wa_batch_stats 共 {n_rows} 行；压测行 ratio 与 "
                      f"phys/logical 重算一致；零流行 ratio=0；12 个扫描档行齐全且比值自洽")
        conn.close()

        # ---- 7. 对象存储原始计数 ----
        st, raw_bytes, _ = http("GET", base, f"/api/raw/{stress_batch_id}", raw=True)
        raw_obj = json.loads(raw_bytes.decode("utf-8"))
        raw_ok = (st == 200 and raw_obj.get("schema") == wa_server.SCHEMA_VERSION
                  and raw_obj["batch_id"] == stress_batch_id
                  and raw_obj["summary"]["write_count"] == 10000
                  and raw_obj["summary"]["logical_bytes"] == 5_120_000
                  and raw_obj["summary"]["physical_bytes"] == 15_360_000
                  and len(raw_obj["writes"]) == 10000
                  and all(w["logical_len"] == 512 and w["frame_bytes"] == 1536
                          and w["blocks"] == 1 for w in raw_obj["writes"]))
        record(raw_ok, "对象存储原始对象（/api/raw）含万条逐次计数，每条 512B→1536 帧，"
                       "汇总与 DB 行一致")

        # 用 DB 行里的 bucket/key 定位磁盘对象并核对 sha256 元数据。
        conn = sqlite3.connect(str(service.db_path))
        bk = conn.execute("SELECT raw_object_bucket, raw_object_key FROM wa_batch_stats "
                          "WHERE batch_id=?", (stress_batch_id,)).fetchone()
        conn.close()
        obj_file = home / "objects" / bk[0] / bk[1]
        meta_file = Path(str(obj_file) + ".meta.json")
        meta = json.loads(meta_file.read_text(encoding="utf-8"))
        sha_ok = hashlib.sha256(obj_file.read_bytes()).hexdigest() == meta["sha256"]
        n_objects = sum(1 for p in (home / "objects").rglob("*.json")
                        if not p.name.endswith(".meta.json"))
        record(obj_file.is_file() and sha_ok and meta["size"] == obj_file.stat().st_size,
               f"原始对象落盘 {obj_file.relative_to(home)}（{obj_file.stat().st_size} 字节），"
               f"sha256 与 .meta.json 一致；对象存储内共 {n_objects} 个原始计数对象")

        st, zero_raw, _ = http("GET", base, "/api/raw/" + zero["batch_id"], raw=True)
        zr = json.loads(zero_raw.decode("utf-8"))
        record(st == 200 and len(zr["writes"]) == 1 and zr["writes"][0]["frame_bytes"] == 0,
               "零流量批的原始对象同样可取回，逐次记录为 0 字节且无异常")

        # ---- 8. 列表接口与汇总 ----
        st, listing = http("GET", base, "/api/batches?limit=500")
        totals = listing.get("totals", {})
        list_ok = (st == 200 and len(listing.get("batches", [])) >= n_rows
                   and all("amp_ratio" in b for b in listing["batches"])
                   and abs(totals["amp_ratio"] - totals["physical_bytes"]
                           / totals["logical_bytes"]) < 1e-12
                   and totals["logical_bytes"] > 0)
        record(list_ok, f"GET /api/batches 返回 {len(listing.get('batches', []))} 批，"
                        f"totals logical={totals.get('logical_bytes')} "
                        f"physical={totals.get('physical_bytes')} "
                        f"overall_ratio={totals.get('amp_ratio'):.6f}（由两总数相除）")

    finally:
        httpd.shutdown()
        service.close()

    failed = [m for ok, m in CHECKS if not ok]
    verdict = "PASS" if not failed else "FAIL"
    LINES.append("")
    LINES.append(f"checks={len(CHECKS)} failures={len(failed)}")
    LINES.append(f"VERDICT: {verdict}")
    record_path = Path(args.record)
    record_path.parent.mkdir(parents=True, exist_ok=True)
    record_path.write_text("\n".join(LINES) + "\n", encoding="utf-8")
    print(f"\nrecord written: {record_path}", flush=True)
    return 0 if not failed else 1


if __name__ == "__main__":
    raise SystemExit(main())
