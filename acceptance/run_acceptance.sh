#!/usr/bin/env bash
# =====================================================================
# acceptance/run_acceptance.sh —— writeamp 修复的完整验收
#
# 产出六份相互独立的实测记录到 artifacts/acceptance/，每份自带 VERDICT：
#   record_1_unit_gates.txt   tests/test_writeamp 全量断言
#                             （ASan+UBSan 与 plain 两种 -O2 构建，退出码为准）
#   record_2_timing_20ns.txt  wa_record 单次记录 <=20ns 的 -O2 基准
#                             （批量时钟最差轮均值 + rdtsc 逐调用分布，跑 3 轮）
#   record_3_disk_10k.txt     10000 次 512B 写入的独立盘测
#                             （C 探针 + 系统 stat/du 三方数字对齐）
#   record_4_block_sweep.txt  块大小 512B..1MiB 十二档比值表与单调判定
#   record_5_logical_sweep.txt 逻辑量 0..1MiB 274 档扫描与零安全摘录
#   record_6_server_e2e.txt   服务端/SQLite/API/对象存储/前端全链路 E2E
# 任一份判负只看它自己那份记录；最后 SUMMARY 汇总，脚本以非零退出。
# =====================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/artifacts/acceptance"
ACC="$ROOT/build/accept"
CC="${CC:-cc}"
mkdir -p "$OUT" "$ACC/disk"

TS="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
HOST="$(uname -srm)"
CC_VER="$($CC --version 2>/dev/null | head -1 || echo unknown)"

header() {
    echo "# generated: $TS"
    echo "# host: $HOST"
    echo "# compiler: $CC_VER"
    echo "# root: $ROOT"
    echo
}

# 运行一条命令并把输出同时存到临时日志；返回命令退出码。
run_capture() {
    local log="$1"; shift
    "$@" >"$log" 2>&1
    return $?
}

FAIL_COUNT=0
note_fail() { FAIL_COUNT=$((FAIL_COUNT + 1)); }

# ---------------------------------------------------------------------
# 干净重建（build/ 全部是生成物；源码与 artifacts 记录不受影响）
# ---------------------------------------------------------------------
echo "== [0] make clean =="
make -C "$ROOT" clean >/dev/null 2>&1 || true
mkdir -p "$ACC/disk"

# ---------------------------------------------------------------------
# Record 1：C 验收测试，ASan+UBSan 与 plain 两种构建
# ---------------------------------------------------------------------
echo "== [1] unit gates (asan + plain) =="
R1="$OUT/record_1_unit_gates.txt"
ASAN_LOG="$OUT/.run_asan.log"
PLAIN_LOG="$OUT/.run_plain.log"

make -C "$ROOT" MODE=asan build/asan/test_writeamp >"$OUT/.build_asan.log" 2>&1
ASAN_BUILD=$?
make -C "$ROOT" MODE=plain build/plain/test_writeamp >"$OUT/.build_plain.log" 2>&1
PLAIN_BUILD=$?

"$ROOT/build/asan/test_writeamp" >"$ASAN_LOG" 2>&1
ASAN_RUN=$?
"$ROOT/build/plain/test_writeamp" >"$PLAIN_LOG" 2>&1
PLAIN_RUN=$?

ASAN_SAN=$(grep -cE 'ERROR: AddressSanitizer|runtime error:|UndefinedBehaviorSanitizer|SUMMARY: (AddressSanitizer|UndefinedBehavior)' "$ASAN_LOG" || true)
PLAIN_SAN=$(grep -cE 'ERROR: AddressSanitizer|runtime error:|UndefinedBehaviorSanitizer' "$PLAIN_LOG" || true)
ASAN_PASS=$(grep -c 'WRITEAMP_RESULT pass' "$ASAN_LOG" || true)
PLAIN_PASS=$(grep -c 'WRITEAMP_RESULT pass' "$PLAIN_LOG" || true)
ASAN_CHECKS=$(sed -n 's/^WRITEAMP_RESULT pass checks=\([0-9]*\)$/\1/p' "$ASAN_LOG" | tail -1)
PLAIN_CHECKS=$(sed -n 's/^WRITEAMP_RESULT pass checks=\([0-9]*\)$/\1/p' "$PLAIN_LOG" | tail -1)

{
    header
    echo "## ASan+UBSan 构建（Makefile 默认 MODE=asan，-O2 -g + sanitizers）"
    echo "build_exit=$ASAN_BUILD run_exit=$ASAN_RUN sanitizer_diagnostics=$ASAN_SAN pass_marker=$ASAN_PASS checks=$ASAN_CHECKS"
    echo "----- 完整测试输出 -----"
    cat "$ASAN_LOG"
    echo
    echo "## plain 构建（MODE=plain，-O2 无 sanitizer）"
    echo "build_exit=$PLAIN_BUILD run_exit=$PLAIN_RUN sanitizer_diagnostics=$PLAIN_SAN pass_marker=$PLAIN_PASS checks=$PLAIN_CHECKS"
    echo "----- 完整测试输出 -----"
    cat "$PLAIN_LOG"
    echo
    if [ "$ASAN_BUILD" -eq 0 ] && [ "$ASAN_RUN" -eq 0 ] && [ "$ASAN_SAN" -eq 0 ] && [ "$ASAN_PASS" -ge 1 ] \
       && [ "$PLAIN_BUILD" -eq 0 ] && [ "$PLAIN_RUN" -eq 0 ] && [ "$PLAIN_SAN" -eq 0 ] && [ "$PLAIN_PASS" -ge 1 ]; then
        echo "VERDICT: PASS (ASan+UBSan ${ASAN_CHECKS} 项、plain ${PLAIN_CHECKS} 项断言全部通过，零 sanitizer 诊断)"
    else
        echo "VERDICT: FAIL (asan build=$ASAN_BUILD run=$ASAN_RUN san=$ASAN_SAN pass=$ASAN_PASS checks=$ASAN_CHECKS; plain build=$PLAIN_BUILD run=$PLAIN_RUN san=$PLAIN_SAN pass=$PLAIN_PASS checks=$PLAIN_CHECKS)"
        note_fail
    fi
} >"$R1"
cat "$R1" | tail -8

# ---------------------------------------------------------------------
# Record 2：20ns 计时基准，-O2，跑 3 轮
# ---------------------------------------------------------------------
echo "== [2] timing gate <= 20ns =="
R2="$OUT/record_2_timing_20ns.txt"
make -C "$ROOT" build/accept/bench_record >"$OUT/.build_bench.log" 2>&1
BENCH_BUILD=$?
{
    header
    echo "# 计时对象：wa_record()（写入路径登记一次逻辑/物理计数的热函数）"
    echo "# 编译：gcc -O2 -fPIC 同级优化；判定用批量时钟最差轮均值，限值 20ns"
    echo "bench_build_exit=$BENCH_BUILD"
    all_pass=1
    for i in 1 2 3; do
        echo
        echo "----- bench run $i -----"
        "$ACC/bench_record" 2>&1 | tee "$OUT/.bench_$i.log"
        code=${PIPESTATUS[0]}
        v=$(grep '^VERDICT:' "$OUT/.bench_$i.log" | tail -1)
        worst=$(grep -oE 'batch_worst_round_ns=[0-9.]+' "$OUT/.bench_$i.log" | tail -1 | cut -d= -f2)
        echo "run_$i exit=$code worst_round_mean_ns=$worst $v"
        if [ "$code" -ne 0 ] || ! echo "$v" | grep -q 'VERDICT: PASS'; then
            all_pass=0
        fi
    done
    echo
    if [ "$BENCH_BUILD" -eq 0 ] && [ "$all_pass" -eq 1 ]; then
        echo "VERDICT: PASS (三轮 -O2 基准 batch_worst_round_ns 均远小于 20ns 限值，逐轮数值与分布见上)"
    else
        echo "VERDICT: FAIL (bench_build=$BENCH_BUILD all_runs_pass=$all_pass)"
        note_fail
    fi
} >"$R2"
grep -E 'batch_worst_round_ns|percall_raw_p50|VERDICT' "$R2" | tail -12

# ---------------------------------------------------------------------
# Record 3：一万次写入与盘上实测三方对齐
# ---------------------------------------------------------------------
echo "== [3] 10k disk cross-check =="
R3="$OUT/record_3_disk_10k.txt"
make -C "$ROOT" build/accept/disk_probe >"$OUT/.build_diskprobe.log" 2>&1
PROBE_BUILD=$?
BIN="$ACC/disk/wa10k.bin"
rm -f "$BIN"
"$ACC/disk_probe" "$BIN" 512 10000 512 >"$OUT/.disk_probe.log" 2>&1
PROBE_RUN=$?
STAT_SIZE=$(stat -c '%s' "$BIN" 2>/dev/null || echo 0)
STAT_BLOCKS=$(stat -c '%b' "$BIN" 2>/dev/null || echo 0)
DU_APP=$(du -B1 --apparent-size "$BIN" 2>/dev/null | awk '{print $1}')
DU_512=$(du -B512 "$BIN" 2>/dev/null | awk '{print $1}')
PROBE_VERDICT=$(grep '^VERDICT:' "$OUT/.disk_probe.log" | tail -1)
{
    header
    echo "## C 探针（wa_frame_write 真实块帧 + wa_record 计数 + fstat）"
    cat "$OUT/.disk_probe.log"
    echo
    echo "## 系统独立测量（不经 C 计数）"
    echo "stat_size=$STAT_SIZE stat_512blocks=$STAT_BLOCKS"
    echo "du_apparent_bytes=$DU_APP du_512blocks=$DU_512"
    echo "expected_bytes=15360000 (10000 x (512 data + 1024 commit))"
    echo "probe_run_exit=$PROBE_RUN probe_build_exit=$PROBE_BUILD $PROBE_VERDICT"
    echo
    if [ "$PROBE_BUILD" -eq 0 ] && [ "$PROBE_RUN" -eq 0 ] \
       && [ "$STAT_SIZE" -eq 15360000 ] && [ "$DU_APP" -eq 15360000 ] \
       && [ "$STAT_BLOCKS" -eq 30000 ] && echo "$PROBE_VERDICT" | grep -q 'VERDICT: PASS'; then
        echo "VERDICT: PASS (C 计数 phys、fstat st_size、stat、du 四方同为 15,360,000 字节，ratio=3.0)"
    else
        echo "VERDICT: FAIL (probe=$PROBE_RUN stat=$STAT_SIZE du=$DU_APP blocks=$STAT_BLOCKS)"
        note_fail
    fi
} >"$R3"
cat "$R3" | grep -E 'counter|disk fstat|stat_size|du_|VERDICT'

# ---------------------------------------------------------------------
# Record 4：块大小十二档扫描表与单调判定（从 Record 1 的 ASan 完整输出摘录）
# ---------------------------------------------------------------------
echo "== [4] block-size sweep =="
R4="$OUT/record_4_block_sweep.txt"
SWEEP_T3="$(awk '/\[T3\]/{f=1;next} /\[T6\]/{f=0} f' "$ASAN_LOG")"
# T3 计数比值行：ok: B=512      ratio=3.000000（...）
RATIO_LIST="$(printf '%s\n' "$SWEEP_T3" | grep -oE 'B=[0-9]+[[:space:]]+ratio=[0-9.]+' \
    | sed -E 's/B=([0-9]+)[[:space:]]+ratio=([0-9.]+)/\1 \2/')"
MONO=$(printf '%s\n' "$RATIO_LIST" | awk '
    NR==1 { prev=$2; first=$2; next }
    { if ($2 >= prev) { bad=1; printf "non-decreasing at B=%s r=%s prev=%s\n", $1, $2, prev }
      prev=$2; last=$2 }
    END { if (!bad) print "strictly_decreasing=yes"; printf "first_ratio=%s last_ratio=%s gears=%d\n", first, last, NR }')
T6_LINES="$(awk '/\[T6\]/{f=1} /\[T4\]/{f=0} f' "$ASAN_LOG" | grep -E 'ok B=|FAIL')"
{
    header
    echo "# 数据来源：record_1 的 ASan 测试 T3（计数模型+两数比值）与 T6（每档真实落盘）"
    echo
    echo "## T3 十二档计数/比值"
    printf '%s\n' "$SWEEP_T3" | grep -E 'ok: B=|FAIL' || true
    echo
    echo "## T6 十二档真实写盘抽查（每档 4 帧，fstat 字节与计数相等）"
    printf '%s\n' "$T6_LINES"
    echo
    echo "## 单调判定（awk 逐档比较）"
    printf '%s\n' "$MONO"
    T3_FAIL=$(printf '%s\n' "$SWEEP_T3" | grep -c 'FAIL' || true)
    T6_FAIL=$(printf '%s\n' "$T6_LINES" | grep -c 'FAIL' || true)
    if printf '%s\n' "$MONO" | grep -q 'strictly_decreasing=yes' \
       && printf '%s\n' "$MONO" | grep -q 'first_ratio=3.000000' \
       && [ "$T3_FAIL" -eq 0 ] && [ "$T6_FAIL" -eq 0 ]; then
        echo "VERDICT: PASS (512B..1MiB 十二档每档物理按实际落盘记、ratio=phys/logical、严格递减，首档 3.0)"
    else
        echo "VERDICT: FAIL (t3_fail=$T3_FAIL t6_fail=$T6_FAIL)"
        note_fail
    fi
} >"$R4"
grep -E 'ratio=|strictly|first_ratio|VERDICT' "$R4" | tail -16

# ---------------------------------------------------------------------
# Record 5：逻辑量 0..1MiB 扫描与零安全（摘录 T1/T4）
# ---------------------------------------------------------------------
echo "== [5] logical sweep & zero safety =="
R5="$OUT/record_5_logical_sweep.txt"
T1="$(awk '/\[T1\]/{f=1} /\[T2\]/{f=0} f' "$ASAN_LOG")"
T4="$(awk '/\[T4\]/{f=1} /\[T5\]/{f=0} f' "$ASAN_LOG")"
ZERO_FAIL=$(printf '%s\n' "$T1" "$T4" | grep -c 'FAIL' || true)
COVERAGE=$(printf '%s\n' "$T4" | grep -oE '逻辑扫描共覆盖 [0-9]+ 个逻辑量档位' | tail -1)
{
    header
    echo "## T1 逻辑量为零不崩（ASan+UBSan 下整数除零会被 UBSan 报出）"
    printf '%s\n' "$T1"
    echo
    echo "## T4 逻辑量 0..1MiB 逐档（每 4096 稠密 257 点 + 17 边界奇数）"
    printf '%s\n' "$T4"
    echo
    echo "coverage: $COVERAGE"
    if [ "$ZERO_FAIL" -eq 0 ] && echo "$COVERAGE" | grep -q '274' \
       && [ "$ASAN_RUN" -eq 0 ]; then
        echo "VERDICT: PASS (零流量各口径不崩；274 个逻辑量档位全部通过)"
    else
        echo "VERDICT: FAIL (zero/sweep FAIL lines=$ZERO_FAIL coverage='$COVERAGE' asan_run=$ASAN_RUN)"
        note_fail
    fi
} >"$R5"
grep -E 'ok:|FAIL|覆盖|VERDICT' "$R5" | tail -14

# ---------------------------------------------------------------------
# Record 6：服务端全链路 E2E（脚本自己写 record_6 并给 VERDICT）
# ---------------------------------------------------------------------
echo "== [6] server / sqlite / api / object-store / frontend e2e =="
R6="$OUT/record_6_server_e2e.txt"
python3 -I "$ROOT/server/verify_e2e.py" --home "$ACC/wa-e2e-home" --record "$R6" \
    >"$OUT/.e2e_stdout.log" 2>&1
E2E_RUN=$?
if [ "$E2E_RUN" -ne 0 ] || ! grep -q '^VERDICT: PASS' "$R6"; then
    note_fail
    echo "  E2E 有失败，见 $R6"
fi
tail -6 "$R6"

# ---------------------------------------------------------------------
# SUMMARY
# ---------------------------------------------------------------------
SUM="$OUT/SUMMARY.txt"
{
    header
    echo "writeamp acceptance summary"
    echo
    for r in "$R1" "$R2" "$R3" "$R4" "$R5" "$R6"; do
        name="$(basename "$r")"
        v="$(grep '^VERDICT:' "$r" | tail -1)"
        printf '%-32s %s\n' "$name" "${v:-MISSING}"
    done
    echo
    if [ "$FAIL_COUNT" -eq 0 ]; then
        echo "OVERALL: PASS —— 六份记录全部通过"
    else
        echo "OVERALL: FAIL —— $FAIL_COUNT 份记录判负"
    fi
} | tee "$SUM"

# 清理中间临时日志（保留六份 record 与 .run/.build 原始日志供复核？
# 保留 .run_asan/.run_plain/.bench_*/.disk_probe/.e2e_stdout 作为原始输出，
# 但删掉 .build_* 与 .tmp 无关文件；这里全部保留在 artifacts/acceptance，
# 它们是评审证据的一部分。）
echo
echo "records in $OUT:"
ls -1 "$OUT" | sed 's/^/  /'

exit "$FAIL_COUNT"
