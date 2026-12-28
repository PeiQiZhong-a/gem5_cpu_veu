#!/usr/bin/env bash
set -euo pipefail
probe=$(realpath "$2")
cd "$1"
dut=top_sau_regress_tb.u_dut.u_dut_kui
pins=("$dut.clk" "$dut.ibus_out_req" "$dut.ibus_out_addr")
for pin in csr_addr csr_we csr_re csr_write_type csr_wdata csr_vestart csr_ready_veu csr_rdata_veu; do
    pins+=("$dut.$pin")
done
for pin in crossbar_start crossbar_done sram_enable sram_addr sram_wstrb sram_wdata sram_rdata; do
    pins+=("$dut.veu_$pin")
done
stage=$(mktemp -d "$PWD/.vector.XXXXXXXX")
"$probe" --max-scopes 1 --max-signals 1 --csv "$stage/veu_wave.csv" "$PWD/wave.fsdb" \
    "${pins[@]}" > veu_probe.log 2>&1
grep -q "extracted signals=${#pins[@]} requested=${#pins[@]}" veu_probe.log
test -s "$stage/veu_wave.csv"
gzip "$stage/veu_wave.csv"
mv "$stage/veu_wave.csv.gz" .
rmdir "$stage"
