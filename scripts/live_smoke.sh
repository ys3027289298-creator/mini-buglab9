#!/usr/bin/env bash
# live_smoke.sh —— 以真实子进程启动 `python3 -m server.app`，用 curl 打全链路，
# 并校验临时目录里的 SQLite 回收表与对象存储 JSON。结束自动停服。
set -euo pipefail
cd "$(dirname "$0")/.."

PORT="${FRAG_SMOKE_PORT:-18080}"
RUN="$(mktemp -d /tmp/frag-live-XXXXXX)"
export FRAG_RUN_DIR="$RUN" FRAG_PORT="$PORT" FRAG_QUIET=1
echo "live smoke run dir: $RUN"

make libfrag >/dev/null
python3 -m server.app --host 127.0.0.1 --port "$PORT" >"$RUN/server.log" 2>&1 &
SRV=$!
cleanup() { kill "$SRV" 2>/dev/null || true; wait "$SRV" 2>/dev/null || true; }
trap cleanup EXIT

BASE="http://127.0.0.1:$PORT"
curl -sf --retry 60 --retry-connrefused --retry-delay 0 --max-time 3 \
    "$BASE/api/health" -o /dev/null
echo "server ready"

check() { # desc  expected-substring  actual-file-or-stdin
  local desc="$1" needle="$2"; shift 2
  if printf '%s' "$*" | grep -Fq "$needle"; then
    echo "PASS: $desc"
  else
    echo "FAIL: $desc (missing '$needle')"; echo "--- response ---"; printf '%s\n' "$*" | head -20
    exit 1
  fi
}

HTML="$(curl -sf "$BASE/")"
check "前端首页含仪表盘标记" "碎片监控" "$HTML"

HEALTH="$(curl -sf "$BASE/api/health")"
check "health ok" '"ok": true' "$HEALTH"

TRIM8="$(curl -sf -X POST "$BASE/api/scenario/trim8")"
check "trim8 连续块正确段数=1" '"correct_segments": 1' "$TRIM8"
check "trim8 旧口径误报=8" '"buggy_segments_per_block": 8' "$TRIM8"

STORY="$(curl -sf -X POST "$BASE/api/scenario/story")"
check "story 旧口径九成" '"fragmentation_pct": 90.0' "$STORY"
check "story 正确一成" '"fragmentation_pct": 10.0' "$STORY"

WRITE="$(curl -sf -X POST "$BASE/api/write" -H 'Content-Type: application/json' \
    -d '{"key":"smoke-object","data":"live smoke write path"}')"
check "写入返回起始块" '"start_block": 0' "$WRITE"

FRAG="$(curl -sf "$BASE/api/fragmentation")"
check "碎片接口返回段数字段" '"segments":' "$FRAG"

REC="$(curl -sf "$BASE/api/reclaims?limit=10")"
check "回收表接口有记录" '"reclaim_id": "rec-' "$REC"

# 再走一次 DELETE 写入路径。
DEL="$(curl -sf -X DELETE "$BASE/api/objects/smoke-object")"
check "删除触发回收" '"source": "write"' "$DEL"

# 落盘校验：对象存储清单数量 + SQLite 回收表行数。
NJSON="$(find "$RUN/objstore/reclaim-results" -name '*.json' | wc -l | tr -d ' ')"
echo "object-store manifests: $NJSON"
[ "$NJSON" -ge 3 ] || { echo "FAIL: 对象存储清单不足 3 个"; exit 1; }
NROWS="$(python3 - "$RUN/fragserver.db" <<'PY'
import sqlite3, sys
con = sqlite3.connect(sys.argv[1])
print(con.execute("SELECT COUNT(*) FROM reclaim_records").fetchone()[0])
PY
)"
echo "sqlite reclaim_records rows: $NROWS"
[ "$NROWS" -ge 3 ] || { echo "FAIL: 回收表行数不足 3"; exit 1; }

echo "LIVE SMOKE ALL PASS (run dir kept at $RUN)"
