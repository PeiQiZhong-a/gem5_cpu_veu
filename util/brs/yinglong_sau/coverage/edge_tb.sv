// Module tests only. The CPU and its RTL are not instrumented by this wrapper.
module edge_tb (
    input logic clk, rst_n, start, last, reg_done, upd, wr, seed_loop,
    input logic [5:0] flows, ins,
    input logic [7:0] finish,
    input logic token0, direct_tokens,
    output logic [2:0] core,
    output logic [1:0] instruction,
    output logic [6:0] count,
    output logic done,
    output logic [7:0] token_out, final_done, stream,
    output logic [15:0] states
);
    scheduler #(.SA_SIZE(32)) ctrl (
        .clk(clk), .rst_n(rst_n), .start(start), .conv_kernal_i(3'd0),
        .reuse_mode_i(2'd1), .trans_mode_i(2'd1), .sa_flowmode_i(2'd1),
        .flow_times_i(flows), .ins_times_i(ins), .shift_flag_i(1'b0),
        .load_done_flag(last), .reuse_load_done_flag(1'b0),
        .register_load_done_flag(reg_done), .execute_finished(1'b0),
        .update_finished(upd), .write_finished(wr), .last_flow_time_clear_i(1'b0),
        .last_ins_flag_o(), .next_execute_start(), .crossbar_done(done),
        .input_switch_o(), .last_flow_time_o(), .last_ins_time_o(),
        .last_ins_time_clear_o(), .flow_end_o(), .core_state_o());
    // Fault injection for the unreachable source pair, released before reset.
    always @(seed_loop) begin
        if (seed_loop) force ctrl.cur_ins_state = SA_pkg::INS_LOOP;
        else release ctrl.cur_ins_state;
    end
    assign core = ctrl.cur_state;
    assign instruction = ctrl.cur_ins_state;
    assign count = ctrl.flow_times_cnt;

    // Control run keeps the chain intact. The directed run exercises each
    // SA_ROW input port independently on that row's final array pulse.
    wire [7:0] chain = {token_out[6:0], token0};
    for (genvar r = 0; r < 8; ++r) begin : rows
        SA_ROW #(.COL_NUM(32)) dut (
            .clk_i(clk), .rst_ni(rst_n), .EN_i(finish[r]), .pe_wstrb_i('1),
            .acc_finish_flag_i(finish[r]), .pe_inst_i('0), .active_left_i('0),
            .in_weight_above_i('0), .out_weight_below_o(), .pe_wstrb_o(),
            .score_row_o_q(), .OS_valid_o(final_done[r]), .PE_valid_o(),
            .stream_valid_o(stream[r]),
            .token_i(direct_tokens ? final_done[r] : chain[r]),
            .token_o(token_out[r]));
        assign states[2*r+:2] = dut.state;
    end
endmodule
