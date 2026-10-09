#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname "$0")/../.."
# Existing local Python and GCC used for this gem5 tree.
export PATH="/home/ic/python38/bin:/opt/rh/gcc-toolset-11/root/usr/bin:/usr/bin:/bin"
export PYTHONPATH="/home/zly/work/.venv-gem5/lib64/python3.6/site-packages${PYTHONPATH:+:$PYTHONPATH}"
/home/ic/python38/bin/python3 -c 'import SCons.Script; SCons.Script.main()' \
    build/RISCV/gem5.opt -j4 "$@"
