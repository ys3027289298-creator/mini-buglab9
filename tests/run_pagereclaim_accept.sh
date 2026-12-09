#!/usr/bin/env bash
# 页回收（pagereclaim）八条验收标准的一键验收脚本。
#
#   tests/run_pagereclaim_accept.sh
#
# 覆盖：
#   1) ref>0 的页不被回收；2) ref==0 的页必能回收；3) 回收后槽位不再被访问；
#   4) 回收数 <= 请求数；5) 单次回收 <= 200ns（-O2 严格门）；
#   6) 连续一万次回收后引用数与结果一致；
#   7) 页数 16..1000000 各档满足前四条（逐档 -DPG 编译）；
#   8) 引用数 1..1000 每档满足前两条。
# 另在 ASan/UBSan 下运行功能套件，并通过 Makefile 构建出厂测试。
# 退出码 0 表示全部通过。
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BD="$ROOT/build/pgr-accept"
CC="${CC:-gcc}"
WARN=(-std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -I"$ROOT/include")
TIERS=(16 32 64 128 256 512 1000 1024 2048 4096 10000 16384 65536 100000 262144 1000000)
FAILS=0

mkdir -p "$BD"

say() { printf '\n========== %s ==========\n' "$*"; }
record() { # record <名称> <退出码>
    if [ "$2" -eq 0 ]; then printf '[PASS] %s\n' "$1";
    else printf '[FAIL] %s (exit=%s)\n' "$1" "$2"; FAILS=$((FAILS + 1)); fi
}
build_run() { # build_run <名称> <输出二进制> <编译参数...> -- <运行参数...>
    local name="$1" bin="$2"; shift 2
    local -a ccargs=() runargs=()
    local sep=0 a
    for a in "$@"; do
        if [ "$a" = "--" ]; then sep=1; continue; fi
        if [ "$sep" -eq 0 ]; then ccargs+=("$a"); else runargs+=("$a"); fi
    done
    say "BUILD $name"
    "$CC" "${WARN[@]}" "${ccargs[@]}" -o "$bin" "$ROOT/src/pagereclaim.c"
    local rc=$?
    record "build: $name" "$rc"
    if [ "$rc" -ne 0 ]; then return; fi
    say "RUN $name"
    "$bin" "${runargs[@]}"
    record "run: $name" "$?"
}

# 0) Makefile 出厂构建（默认 ASan+UBSan），含重写后的回归测试与完整验收套件
say "make all (ASan/UBSan, 含 test_pagereclaim / test_pagereclaim_accept)"
make -C "$ROOT" all >"$BD/make-all.log" 2>&1
record "make all" "$?"
if [ -x "$ROOT/build/asan/test_pagereclaim" ]; then
    "$ROOT/build/asan/test_pagereclaim"; record "make-built test_pagereclaim (ASan)" "$?"
fi
if [ -x "$ROOT/build/asan/test_pagereclaim_accept" ]; then
    "$ROOT/build/asan/test_pagereclaim_accept"; record "make-built test_pagereclaim_accept (ASan/UBSan)" "$?"
fi

# 1) 回归测试：plain -O2 与 ASan/UBSan -O1
build_run "regression -O2"            "$BD/regress_o2"   -O2 "$ROOT/tests/test_pagereclaim.c"
build_run "regression ASan+UBSan"     "$BD/regress_asan" -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer "$ROOT/tests/test_pagereclaim.c"

# 2) 八条标准综合套件：plain -O2（含 200ns 硬门）与 ASan/UBSan
build_run "accept suite -O2"          "$BD/accept_o2"    -O2 "$ROOT/tests/test_pagereclaim_accept.c"
build_run "accept suite ASan+UBSan"   "$BD/accept_asan"  -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer "$ROOT/tests/test_pagereclaim_accept.c"

# 3) TSan 观察数据竞争（本组件为单表顺序调用，预期无报告）。
#    本机 WSL2 内核 6.18 + ASLR 下 TSan 启动即 FATAL "unexpected memory mapping"
#    （与代码无关，空程序同样如此）；用 setarch -R 关闭 ASLR 后可正常运行。
say "BUILD accept suite TSan"
"$CC" "${WARN[@]}" -O1 -g -fsanitize=thread -fno-omit-frame-pointer -lpthread \
    "$ROOT/tests/test_pagereclaim_accept.c" "$ROOT/src/pagereclaim.c" -o "$BD/accept_tsan"
record "build: accept suite TSan" "$?"
if [ -x "$BD/accept_tsan" ]; then
    if command -v setarch >/dev/null 2>&1; then
        setarch "$(uname -m)" -R "$BD/accept_tsan"
        record "run: accept suite TSan (setarch -R)" "$?"
    else
        "$BD/accept_tsan"
        record "run: accept suite TSan" "$?"
    fi
fi

# 4) 标准 7：容量档位 16..1000000，逐档 -DPG 编译并验证前四条
for p in "${TIERS[@]}"; do
    build_run "scale PG=$p -O2" "$BD/scale_$p" -O2 -DPG="$p" "$ROOT/tests/pagereclaim_scale.c"
done
# 大档位在 sanitizer 下抽两档验证无越界/未定义行为
for p in 16 1024; do
    build_run "scale PG=$p ASan" "$BD/scale_${p}_asan" -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -DPG="$p" "$ROOT/tests/pagereclaim_scale.c"
done

# 5) 标准 5：200ns 严格性能门（出厂 PG=16，-O2）
build_run "perf 200ns gate PG=16 -O2" "$BD/perf_gate" -O2 "$ROOT/tests/pagereclaim_perf.c"

# 6) 百万页规模耗时仅作观测（不套用 200ns 门，标准 7 只要求大档满足前四条）
build_run "perf report PG=1000000" "$BD/perf_big" -O2 -DPG=1000000 "$ROOT/tests/pagereclaim_perf.c" -- --report

say "SUMMARY"
echo "tier ladder: ${TIERS[*]}"
if [ "$FAILS" -eq 0 ]; then
    echo "ALL PAGERECLAIM ACCEPTANCE CHECKS PASSED"
    exit 0
fi
echo "PAGERECLAIM ACCEPTANCE: $FAILS STEP(S) FAILED (see [FAIL] lines above; build log: $BD/make-all.log)"
exit 1
