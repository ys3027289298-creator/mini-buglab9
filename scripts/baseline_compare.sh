#!/usr/bin/env bash
# 构建并运行 git 原始缺陷版 dcache 的基线对照，输出到 reports/baseline/。
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/reports/baseline"
mkdir -p "$OUT"
CC="${CC:-gcc}"
"$CC" -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra \
  -I"$ROOT/baseline" \
  "$ROOT/baseline/bench_orig.c" "$ROOT/baseline/dcache_orig.c" \
  -o "$OUT/bench_orig"
"$OUT/bench_orig" 2>&1 | tee "$OUT/bench_orig.log"
