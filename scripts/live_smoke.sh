#!/usr/bin/env bash
# 真实 HTTP 服务冒烟：启动 server.app（临时数据目录 + 内核分配的空闲端口），
# 用 curl 走一遍 R1 自重复提交、R2/R4 跨事务与已提交冲突、R3 不同键，
# 并校验前端首页与冲突接口。端口动态分配，避免与机器上其它会话冲突。
set -euo pipefail
cd "$(dirname "$0")/.."

ROOT="$(mktemp -d /tmp/txn-live-smoke-XXXXXX)"
LOG="$ROOT/server.log"
PORT="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')"
SRV=""
cleanup() { [ -n "$SRV" ] && kill "$SRV" 2>/dev/null || true; rm -rf "$ROOT"; }
trap cleanup EXIT

make libtxn >/dev/null
PYTHONPATH=. python3 -m server.app --host 127.0.0.1 --port "$PORT" \
    --data-dir "$ROOT/data" --quiet >"$LOG" 2>&1 &
SRV=$!

B="http://127.0.0.1:$PORT"
ready=0
for _ in $(seq 1 60); do
  if curl -sf --max-time 2 "$B/api/health" >/dev/null 2>&1; then ready=1; break; fi
  if ! kill -0 "$SRV" 2>/dev/null; then echo "server 进程已退出，日志："; cat "$LOG"; exit 1; fi
  sleep 0.25
done
[ "$ready" = 1 ] || { echo "server 未就绪，日志："; cat "$LOG"; exit 1; }

post() { curl -s --max-time 10 -H 'Content-Type: application/json' "$@"; }
jget() { python3 -c 'import sys,json; print(json.load(sys.stdin)'"$1"')'; }

T1=$(post -X POST "$B/api/txns" -d '{"note":"smoke-self"}' | jget '["txn"]["id"]')
post -X POST "$B/api/txns/$T1/write" -d '{"key":"smoke-k","value":"1"}' \
  | grep -q '"verdict": "clean"'
post -X POST "$B/api/txns/$T1/write" -d '{"key":"smoke-k","value":"2"}' \
  | grep -q '"verdict": "self"'
post -X POST "$B/api/txns/$T1/commit" -d '{}' | grep -q '"status": "committed"'

TA=$(post -X POST "$B/api/txns" -d '{"note":"smoke-anchor"}' | jget '["txn"]["id"]')
post -X POST "$B/api/txns/$TA/write" -d '{"key":"smoke-hot","value":"a"}' >/dev/null
post -X POST "$B/api/txns/$TA/commit" -d '{}' >/dev/null

TB=$(post -X POST "$B/api/txns" -d '{"note":"smoke-newcomer"}' | jget '["txn"]["id"]')
CODE=$(curl -s --max-time 10 -o "$ROOT/conflict.json" -w '%{http_code}' \
  -X POST "$B/api/txns/$TB/write" -d '{"key":"smoke-hot","value":"b"}')
[ "$CODE" = "409" ]
grep -q "\"peer_txn_id\": $TA" "$ROOT/conflict.json"
grep -q '"peer_status": "committed"' "$ROOT/conflict.json"

TC=$(post -X POST "$B/api/txns" -d '{}' | jget '["txn"]["id"]')
TD=$(post -X POST "$B/api/txns" -d '{}' | jget '["txn"]["id"]')
post -X POST "$B/api/txns/$TC/write" -d '{"key":"smoke-only-c"}' >/dev/null
post -X POST "$B/api/txns/$TD/write" -d '{"key":"smoke-only-d"}' >/dev/null
post -X POST "$B/api/txns/$TC/commit" -d '{}' | grep -q '"status": "committed"'
post -X POST "$B/api/txns/$TD/commit" -d '{}' | grep -q '"status": "committed"'

curl -sf --max-time 5 "$B/" | grep -q "事务冲突检测控制台"
curl -sf --max-time 5 "$B/api/conflicts?limit=10" | grep -q "smoke-hot"

echo "LIVE SMOKE OK: R1/R2/R3/R4 over real HTTP + SQLite + object store (port $PORT)"
