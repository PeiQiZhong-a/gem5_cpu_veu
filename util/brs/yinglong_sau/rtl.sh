#!/usr/bin/env bash
# Usage: bash rtl.sh CASE_DIR RTL_BUILD_DIR NPI_FSDB_PROBE
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
case_dir=$(realpath "$1")
build=$(realpath "$2")
probe=$(realpath "$3")
cd "$case_dir"
# Run in an isolated directory so concurrent tests don't overwrite VCS logs.
cp "$build/ROM256X128M8B1ROM15_verilog.rcf" .
# Never take a previous run's FSDB or success marker as fresh VCS output.
stage=$(mktemp -d "$case_dir/.capture.XXXXXXXX")
trap 'echo "Incomplete RTL capture in $stage, see $case_dir/sim.log" >&2' ERR
export SAU_FSDB="$stage/wave.fsdb"
"$build/simv" -ucli -i "$here/wave.tcl" "+firmware=$case_dir" \
    +timeout_ns=1200000 -l "$stage/rtl.log" >sim.log 2>&1
test -s "$SAU_FSDB"
grep -Eq "TEST PASSED|TEST FAILED" "$stage/rtl.log"
dut=top_sau_regress_tb.u_dut.u_dut_kui
pins=("$dut.RV_CORE_inst.Core_inst.btbu_i.r_write_pointer")
pins+=("$dut.RV_CORE_inst.Core_inst.csru_i.r_mcycle")
for pin in clk ibus_out_req ibus_out_addr ibus_in_resp ibus_in_rdata \
    dbus_in_resp dbus_in_rdata dma_rvalid dma_rready dma_rdata \
    dma_wvalid dma_wready dma_wdata dma_wlast \
    idma_stream_done_event dbus_out_req dbus_out_addr \
    dbus_out_wdata dbus_out_wstrb sau_crossbar_start sau_crossbar_done \
    sau_sram_enable sau_sram_addr sau_sram_wstrb sau_sram_wdata sau_sram_rdata; do
    pins+=("$dut.$pin")
done
for pin in csr_we csr_re csr_ready csr_wdata csr_addr csr_rdata csr_inst.busy \
    data_A_valid data_B_valid result_final_valid_o flow_end; do
    pins+=("$dut.SAU_1_inst.$pin")
done
if [[ ${SAU_PROBE_FEEDER:-0} == 1 ]]; then
    for pin in input_switch_i trans_mode shift_flag trans1_inRow_en trans2_inRow_en \
        trans0_inRow_en trans1_rden trans2_rden sa_en_i trans0_ready_o trans1_ready_o \
        trans1_outCol trans2_outCol result_final_valid_t sa_shift_ctl; do
        pins+=("$dut.SAU_1_inst.u_trans2sa_top.$pin")
    done
fi
timeout -k 10 300 "$probe" --max-scopes 1 --max-signals 1 --csv "$stage/rtl_wave.csv" "$SAU_FSDB" \
    "${pins[@]}" >probe.log 2>&1
grep -q "extracted signals=${#pins[@]} requested=${#pins[@]}" probe.log
test -s "$stage/rtl_wave.csv"
gzip "$stage/rtl_wave.csv"
mv "$stage"/{wave.fsdb,rtl.log,rtl_wave.csv.gz} .
rmdir "$stage"
