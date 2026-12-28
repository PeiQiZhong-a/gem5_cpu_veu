#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
gem5=$(realpath "$here/../../../..")
rtl=$(realpath "${1:-$gem5/../../npu_lpnpu-yinglong-develop-test}")
out=$(realpath -m "${2:-$gem5/build/yinglong_edges}")
mkdir -p "$out"
d=$rtl/hardware/src/sa_execute
e=$rtl/hardware/src/sa_element
s=$gem5/src/brs/sau
verilator --cc --exe --build -j 6 --top-module edge_tb --Mdir "$out/obj" \
    -Wno-WIDTHEXPAND -Wno-BLKANDNBLK -I"$d" -I"$e" \
    "$d/SA_pkg.sv" "$d/DW02_mult_2_stage.v" "$d/SA_PE.sv" \
    "$d/SA_PE_array.sv" "$d/SA_ROW.sv" "$e/scheduler.sv" \
    "$here/edge_tb.sv" "$here/edge_test.cc" \
    "$s/scheduler.cc" "$s/sa_row.cc" "$s/sa_pe_array.cc" "$s/sa_pe.cc" \
    -CFLAGS "-I$gem5/src -std=c++17 -fno-access-control" > "$out/build.log" 2>&1 || {
        tail -30 "$out/build.log"
        exit 1
    }
"$out/obj/Vedge_tb" | tee "$out/modules.log"
python3 -B "$here/prove.py" "$rtl" "$out"
"${CXX:-g++}" -std=c++17 -O2 -fno-access-control -I"$gem5/src" \
    "$here/replay.cc" "$s"/{timing_sau,feeder,mem_addr,register_addr,register_file_in,register_file_out,sa_engine,sa_feeder,sa_pe,sa_pe_array,sa_row,scheduler,shift_register}.cc \
    -o "$out/replay"
python3 -B "$here/cpu.py" --rtl "$rtl" --out "$out" "${@:3}"
