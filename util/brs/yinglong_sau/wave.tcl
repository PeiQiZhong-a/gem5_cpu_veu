fsdbDumpfile "$env(SAU_FSDB)"
set dut top_sau_regress_tb.u_dut.u_dut_kui
fsdbDumpvars 1 "$dut"
fsdbDumpvars 1 "$dut.SAU_1_inst"
fsdbDumpvars 1 "$dut.SAU_1_inst.csr_inst"
fsdbDumpvars 1 "$dut.RV_CORE_inst.Core_inst.btbu_i"
fsdbDumpvars 1 "$dut.RV_CORE_inst.Core_inst.csru_i.r_mcycle"
if {[info exists env(SAU_PROBE_STATES)] && $env(SAU_PROBE_STATES) eq "1"} {
    set sau "$dut.SAU_1_inst"
    foreach inst {scheduler_inst register_addr_inst mem_addr_inst u_register_file_test
                  u_feeder u_register_file_out u_register_file_out.register_addr_inst
                  u_trans2sa_top} {
        fsdbDumpvars 1 "$sau.$inst"
    }
    for {set i 0} {$i < 8} {incr i} {
        fsdbDumpvars 1 [format {%s.u_trans2sa_top.u_SA_TOP.MACRO_ROW_INST[%d].u_macro_row} $sau $i]
    }
} elseif {[info exists env(SAU_PROBE_FEEDER)] && $env(SAU_PROBE_FEEDER) eq "1"} {
    fsdbDumpvars 1 "$dut.SAU_1_inst.u_trans2sa_top"
}
run
exit
