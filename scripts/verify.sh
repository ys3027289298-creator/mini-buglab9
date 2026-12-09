#!/usr/bin/env bash
# dcache 判据一键验收：C 正确性(ASan) + O3 性能基准 + 缺陷基线对照
# + 服务/数据库/API/前端端到端，产物在 reports/verify-report.md。
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
mkdir -p reports
chmod +x "$ROOT/scripts/baseline_compare.sh" 2>/dev/null || true
exec python3 -I "$ROOT/scripts/verify_dcache.py" "$@"
