#!/usr/bin/env bash
set -euo pipefail

G5_ROOT=/home/zly/work/gem5_cpu_veu
G5_PYROOT=/home/zly/work/.deps/python39/root/usr
G5_PYLIB=/home/zly/work/.deps/python39/root/usr/lib64
ALIGN_ROOT="$G5_ROOT/test_by_agent/cpu_rtl_alignment"
CPU_CASE="$ALIGN_ROOT/results/cpu_mix"
VEU_CASE="$ALIGN_ROOT/results/veu_vadd_128"
CPU_OUT="$CPU_CASE/gem5"
VEU_OUT="$VEU_CASE/gem5"

mkdir -p "$CPU_OUT" "$VEU_OUT"
export LD_LIBRARY_PATH="$G5_PYLIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export PYTHONHOME="$G5_PYROOT"
export BRS_RETIRE_TRACE=1

cd "$G5_ROOT"
build/RISCV/gem5.opt -d "$CPU_OUT" configs/brs/run_pipeline_mini.py \
    --mem-system rtl-npu-lpnpu-mikui-decompress-dma \
    --program-file "$CPU_CASE/instr_mem.hex" \
    --dmem-hex "$CPU_CASE/data_mem.hex" \
    --no-icache --max-cycles 1000 --terminate-on-ebreak \
    --cycle-trace cycle_trace.log \
    >"$CPU_OUT/run.log" 2>&1

build/RISCV/gem5.opt -d "$VEU_OUT" configs/brs/run_pipeline_mini.py \
    --mem-system rtl-npu-lpnpu-mikui-decompress-dma \
    --veu-model timing \
    --veu-timing-profile "$G5_ROOT/configs/brs/veu_timing_profile.csv" \
    --veu-terminal-behavior "$G5_ROOT/configs/brs/veu_terminal_behavior.csv" \
    --veu-cycle-trace "$VEU_OUT/veu_trace.csv" \
    --program-file "$VEU_CASE/instr_mem.hex" \
    --dmem-hex "$VEU_CASE/data_mem.hex" \
    --no-icache --max-cycles 10000 --terminate-on-ebreak \
    --cycle-trace cycle_trace.log \
    >"$VEU_OUT/run.log" 2>&1
