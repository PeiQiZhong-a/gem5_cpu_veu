#!/usr/bin/env bash
set -euo pipefail

G5_ROOT=/home/zly/work/gem5_cpu_veu
G5_PYROOT=/home/zly/work/.deps/python39/root/usr
G5_PYBIN=/home/zly/work/.deps/python39/bin
G5_SCONS=/home/zly/work/.venv-gem5/lib/python3.6/site-packages
G5_TMP="$G5_ROOT/test_by_agent/cpu_rtl_alignment/build_tmp"

mkdir -p "$G5_TMP"
export PYTHONHOME="$G5_PYROOT"
export PYTHONPATH="$G5_SCONS"
export LD_LIBRARY_PATH="$G5_PYROOT/lib64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export PATH="$G5_PYBIN:$PATH"
export TMPDIR="$G5_TMP"

cd "$G5_ROOT"
if [ "$#" -eq 0 ]; then
    set -- build/RISCV/gem5.opt
fi
exec "$G5_PYROOT/bin/python3.9" -m SCons \
    "$@" -j8 --ignore-style
