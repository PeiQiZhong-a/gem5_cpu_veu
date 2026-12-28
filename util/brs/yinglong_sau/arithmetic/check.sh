#!/usr/bin/env bash
# Run the native diagnostics and CPU/SAU decompositions separately.
set -euo pipefail
cd "$(dirname "$0")"
export PYTHONDONTWRITEBYTECODE=1
out=../../../../build/extra_arithmetic
gem5=${GEM5:-../../../../build/SAU/gem5.fast}
python3 test_balanced.py
python3 ../run.py --gem5 "$gem5" --out "$out/direct" --case wide abtd wide_diag abtd_diag
cmp direct.csv "$out/direct/summary.csv"
python3 arithmetic.py --gem5 "$gem5" --out "$out/replay"
cmp summary.csv "$out/replay/summary.csv"
cmp commands.csv "$out/replay/commands.csv"
echo 'PASS arithmetic equivalence. Native CSR discrepancies remain as recorded.'
