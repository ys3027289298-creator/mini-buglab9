#!/usr/bin/env bash
# consread（一致性读）任务书八条验收标准的一键验收脚本。
#
#   bash tests/run_consread_accept.sh
#
# 覆盖：
#   1) 按版本读到该版本当时的值（v1 不再被 v2 覆盖）；
#   2) 版本/键不存在时读不到（返回 0 / HTTP 404）；
#   3) 同一键写三次，三个版本各读各值；
#   4) 单次读 <= 50ns（-O2 严格门，9 轮 200 万次批量均值中位数）；
#   5) 100 万随机版本取值与写入历史一致（单键 100 万 + 1000x1000 网格）；
#   6) 版本号 1..1,000,000 每档满足前三条（小档逐档 + 大档里程碑 + 单表增量 sweep）；
#   7) 键数 1..10,000 每档满足前两条；
#   8) 顺序写入与乱序写入结果一致（64x256 洗牌 + 单键 10 万全乱序）。
# 另含 ASan/UBSan 出厂构建与测试、按档 -D 编译阶梯、TSan 观察、
# 版本表/对象存储/重启重放分层测试，以及 HTTP+前端端到端冒烟。
# 退出码 0 表示全部步骤通过。
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BD="$ROOT/build/cr-accept"
LOGDIR="$ROOT/artifacts/acceptance"
LOG="$LOGDIR/consread_accept.log"
CC="${CC:-gcc}"
WARN=(-std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -I"$ROOT/include")
FAILS=0

mkdir -p "$BD" "$LOGDIR"
# 全量输出同时落 artifacts/acceptance/consread_accept.log（artifacts 不进收尾提交，
# 但留在任务目录供核验与复盘）。
exec > >(tee "$LOG") 2>&1

say() { printf '\n========== %s ==========\n' "$*"; }
record() { # record <名称> <退出码>
    if [ "$2" -eq 0 ]; then printf '[PASS] %s\n' "$1";
    else printf '[FAIL] %s (exit=%s)\n' "$1" "$2"; FAILS=$((FAILS + 1)); fi
}
run_step() { # run_step <名称> <命令...>
    local name="$1"; shift
    say "RUN $name"
    "$@"
    record "$name" "$?"
}
build_step() { # build_step <名称> <输出路径> [编译参数...]
    local name="$1" out="$2"; shift 2
    mkdir -p "$BD"   # 阶段 0 的 `make clean` 会删掉整个 build/，这里重建输出目录
    say "BUILD $name"
    "$CC" "${WARN[@]}" "$@" -o "$out" 2> "$BD/${name}.build.log"
    local rc=$?
    record "build: $name" "$rc"
    if [ "$rc" -ne 0 ]; then tail -40 "$BD/${name}.build.log"; fi
    return $rc
}

echo "consread acceptance start at $(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "root=$ROOT cc=$($CC --version | head -1)"
nproc; grep -m1 'model name' /proc/cpuinfo || true

# ---------- 0) Makefile 出厂构建（默认 ASan+UBSan）并运行 consread 全部测试 ----------
say "make clean all (ASan+UBSan, 全部 20 个组件的测试目标都会编译)"
make -C "$ROOT" clean all > "$BD/make-all.log" 2>&1
mk_rc=$?
record "make clean all" "$mk_rc"
if [ "$mk_rc" -ne 0 ]; then tail -60 "$BD/make-all.log"; fi

for t in test_consread test_consread_accept test_consread_perf test_consread_scale \
         test_consread_layers; do
    bin="$ROOT/build/asan/$t"
    if [ -x "$bin" ]; then
        run_step "ASan/UBSan $t" "$bin"
    else
        record "ASan/UBSan $t (binary missing)" 1
    fi
done

# ---------- 1) -O2 综合验收套件（内含 50ns 严格门）与专用性能门 ----------
build_step "accept_o2" "$BD/accept_o2" -O2 \
    "$ROOT/tests/test_consread_accept.c" "$ROOT/src/consread.c"
[ -x "$BD/accept_o2" ] && run_step "O2 test_consread_accept (8 criteria + 50ns gate)" "$BD/accept_o2"

build_step "perf_o2" "$BD/perf_o2" -O2 \
    "$ROOT/tests/test_consread_perf.c" "$ROOT/src/consread.c"
[ -x "$BD/perf_o2" ] && run_step "O2 test_consread_perf (strict 50ns)" "$BD/perf_o2"

build_step "layers_o2" "$BD/layers_o2" -O2 \
    "$ROOT/tests/test_consread_layers.c" \
    "$ROOT/src/consread.c" "$ROOT/src/cr_object_store.c" \
    "$ROOT/src/cr_version_table.c" "$ROOT/src/cr_repo.c"
[ -x "$BD/layers_o2" ] && run_step "O2 test_consread_layers (VT+object+restart)" "$BD/layers_o2"

# 出厂回归在 -O2 下也跑一遍（含事故原样断言）。
build_step "regress_o2" "$BD/regress_o2" -O2 \
    "$ROOT/tests/test_consread.c" "$ROOT/src/consread.c"
[ -x "$BD/regress_o2" ] && run_step "O2 test_consread (incident regression)" "$BD/regress_o2"

# ---------- 2) 标准 6/7：按档 -D 编译阶梯（-O2 全档） ----------
for n in 1 2 3 16 100 1000 10000 100000 1000000; do
    name="scale_v_$n"
    if build_step "$name" "$BD/$name" -O2 -DCR_VMAX="$n" -DCR_KMAX=1 \
        "$ROOT/tests/test_consread_scale.c" "$ROOT/src/consread.c"; then
        run_step "scale version tier V=$n" "$BD/$name"
    fi
done
for k in 1 2 10 100 1000 10000; do
    name="scale_k_$k"
    if build_step "$name" "$BD/$name" -O2 -DCR_VMAX=1 -DCR_KMAX="$k" \
        "$ROOT/tests/test_consread_scale.c" "$ROOT/src/consread.c"; then
        run_step "scale key tier K=$k" "$BD/$name"
    fi
done

# 大档位在 ASan+UBSan 下抽两档，验证无越界/UB/泄漏。
build_step "scale_v_100k_asan" "$BD/scale_v_100k_asan" -O1 -g \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -DCR_VMAX=100000 -DCR_KMAX=1 \
    "$ROOT/tests/test_consread_scale.c" "$ROOT/src/consread.c"
[ -x "$BD/scale_v_100k_asan" ] && run_step "ASan scale V=100000" "$BD/scale_v_100k_asan"

build_step "scale_k_10k_asan" "$BD/scale_k_10k_asan" -O1 -g \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -DCR_VMAX=1 -DCR_KMAX=10000 \
    "$ROOT/tests/test_consread_scale.c" "$ROOT/src/consread.c"
[ -x "$BD/scale_k_10k_asan" ] && run_step "ASan scale K=10000" "$BD/scale_k_10k_asan"

# ---------- 3) TSan 观察（本组件单线程顺序调用，预期无报告） ----------
if build_step "accept_tsan" "$BD/accept_tsan" -O1 -g -fsanitize=thread \
    -fno-omit-frame-pointer -lpthread \
    "$ROOT/tests/test_consread_accept.c" "$ROOT/src/consread.c"; then
    if command -v setarch >/dev/null 2>&1; then
        run_step "TSan accept (setarch -R, WSL2 ASLR workaround)" \
            setarch "$(uname -m)" -R "$BD/accept_tsan"
    else
        run_step "TSan accept" "$BD/accept_tsan"
    fi
fi

# ---------- 4) 服务端 + 前端 + HTTP 接口端到端冒烟 ----------
if build_step "consread_server" "$BD/consread_server" -O2 -pthread \
    "$ROOT/server/consread_server.c" \
    "$ROOT/src/consread.c" "$ROOT/src/cr_object_store.c" \
    "$ROOT/src/cr_version_table.c" "$ROOT/src/cr_repo.c"; then
    run_step "HTTP+frontend API smoke (incl. restart)" \
        python3 -I "$ROOT/tests/consread_api_smoke.py" \
        --server "$BD/consread_server" --web "$ROOT/web"
fi

# ---------- 汇总 ----------
say "SUMMARY"
echo "log: $LOG"
if [ "$FAILS" -eq 0 ]; then
    echo "ALL CONSREAD ACCEPTANCE CHECKS PASSED"
    echo "consread acceptance end at $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    exit 0
fi
echo "CONSREAD ACCEPTANCE: $FAILS STEP(S) FAILED (see [FAIL] lines and $LOG)"
exit 1
