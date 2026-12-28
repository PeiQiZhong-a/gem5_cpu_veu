#!/usr/bin/env bash
# Offline acceptance. Invoke from anywhere with an optional GEM5 override.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
u=util/brs/yinglong_sau
n=$u/network
GEM5=$(realpath -m "${GEM5:-$PWD/build/SAU/gem5.fast}")
export GEM5
export PYTHONDONTWRITEBYTECODE=1
test -x "$GEM5" || { echo "Missing executable: $GEM5" >&2; exit 1; }

legacy() {
    python3 "$u/run.py" --gem5 "$GEM5" --diagnostics
    cmp "$u/summary.csv" build/yinglong_sau/summary.csv
    cmp "$u/commands.csv" build/yinglong_sau/commands.csv
    python3 "$u/test_boot.py"
    python3 "$u/test_integrity.py"
}
tiled() {
    python3 "$u/run.py" --gem5 "$GEM5" --out build/network_tiled --strict \
        --case gemm_k960 conv_h8 dw_h8 pw_h8
    cmp "$n/tiled.csv" build/network_tiled/summary.csv
    cmp "$n/tiled_commands.csv" build/network_tiled/commands.csv
}
network() {
    python3 "$n/regress.py" --gem5 "$GEM5"
    cmp "$n/summary.csv" build/network_regress/summary.csv
    for name in cnn repeat trained gemm1000; do
        cmp "$n/${name}_commands.csv" "build/network_regress/$name/commands.csv"
    done
    for name in cnn repeat trained; do
        cmp "$n/${name}_layers.csv" "build/network_regress/$name/layers.csv"
    done
    python3 "$n/test_checker.py"
}
shapes() {
    python3 "$n/shapes.py" --gem5 "$GEM5"
    cmp "$n/shapes_commands.csv" build/network_shapes/commands.csv
    cmp "$n/shapes.csv" build/network_shapes/shapes.csv
}
sweep() {
    python3 "$n/regress.py" --gem5 "$GEM5" --sweep 16 --out build/network_sweep
    cmp "$n/sweep_commands.csv" build/network_sweep/commands.csv
    cmp "$n/sweep.csv" build/network_sweep/summary.csv
}

transform() {
    python3 "$u/transform/run_ops.py" --gem5 "$GEM5"
    cmp "$u/transform/summary.csv" build/extra_transform/replay/summary.csv
    cmp "$u/transform/commands.csv" build/extra_transform/replay/commands.csv
}
arithmetic() {
    bash "$u/arithmetic/check.sh"
}
mixed() {
    python3 "$u/mixed/mixed.py" --gem5 "$GEM5"
    cmp "$u/mixed/commands.csv" build/extra_mixed/replay/commands.csv
    python3 "$u/mixed/test_mixed.py"
}

case "${1:-all}" in
    all) python3 "$u/check_acceptance.py"; legacy; tiled; network; shapes; sweep; transform; arithmetic; mixed ;;
    legacy|tiled|network|shapes|sweep|transform|arithmetic|mixed) "$1" ;;
    *) echo "Usage: bash check.sh [all|legacy|tiled|network|shapes|sweep|transform|arithmetic|mixed]" >&2; exit 2 ;;
esac
echo "PASS ${1:-all}"
