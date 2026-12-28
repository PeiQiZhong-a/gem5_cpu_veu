#include "brs/sau/feeder.hh"

#include <algorithm>

namespace gem5
{
namespace brs
{

using CoreState = registerfile_state_e;

void Feeder::reset()
{
    // 模型为所有 FFNR 采用确定的初值。无效数据不作为判断 RTL 等价性的依据。
    current_state = State{};
    shifter.reset();
}

ShiftRegisterInput Feeder::shiftInput(const FeederInput &input) const
{
    return {input.register_file_output.data_o,
            input.register_file_output.data_valid_o,
            input.register_file_output.data_last_o,
            input.register_file_output.data_x_continue_o,
            current_state.config.kernel_size,
            current_state.config.stride_flag};
}

FeederOutput Feeder::evaluate() const
{
    auto output = current_state.output;
    output.register_file_rden_o =
        (current_state.rf_read_trigger || shifter.evaluate({}).data_almost_last_o) &&
        current_state.config.convolution_reuse;
    output.last_flow_time_clear_o = current_state.clear_last_flow;

    return output;
}

void Feeder::clock(const FeederInput &input)
{
    State next_state = current_state;
    const auto &control_stage5 = current_state.control_pipe[4],
               &control_stage6 = current_state.control_pipe[5],
               &control_stage7 = current_state.control_pipe[6];
    const auto &config = current_state.config;
    const bool reuse_b = config.reuse_mode == 2,
               transpose_enabled = config.transpose_mode != 0,
               reuse_enabled = config.reuse_mode != 0;
    const bool input_started = input.EN_i && !current_state.delayed_data_enable;
    const auto shifter_input = shiftInput(input);
    const auto shifter_output = shifter.evaluate(shifter_input);

    // feeder.sv 116-191 行对应指令锁存和控制流水线。
    if (input.ins_valid_i) {
        next_state.config = {
            uint8_t(input.conv_kernal_i & 7U), uint8_t(input.reuse_mode_i & 3U),
            uint8_t(input.register_mode_i & 3U), uint8_t(input.pe_work_mode_i & 3U),
            uint8_t(input.trans_mode_i & 3U), uint8_t(input.flow_times_i & 63U),
            input.stride_flag_i, input.shift_flag_i, input.last_ins_flag_i, true};
    }

    next_state.delayed_data_enable = input.EN_i;
    next_state.delayed_data_last = input.data_last_i;
    next_state.delayed_data = input.data_i;
    next_state.twice_delayed_data = current_state.delayed_data;

    next_state.control_pipe[0] = {
        input.core_state_i, uint8_t(input.input_switch_i & 3U),
        input.last_flow_time_i, input.last_ins_time_i};
    for (unsigned stage = 1; stage < STATE_DELAY; ++stage)
        next_state.control_pipe[stage] = current_state.control_pipe[stage - 1];

    next_state.delayed_core_state = control_stage7.core_state;
    next_state.reuse_load =
        control_stage6.core_state == CoreState::REUSE_LOAD ||
        control_stage6.core_state == CoreState::TRANSPOSE_LOAD ||
        control_stage6.core_state == CoreState::TRANSPOSE_CLIP;
    next_state.register_load = control_stage6.core_state == CoreState::REGISTER_LOAD;
    next_state.delayed_last_flow = control_stage5.last_flow;
    next_state.clear_last_flow = !control_stage7.last_flow && control_stage6.last_flow;
    next_state.last_instruction_rise = !control_stage7.last_ins && control_stage6.last_ins;
    next_state.delayed_last_instruction_rise = current_state.last_instruction_rise;

    // 198-226 行对应 RF 写入和自动读触发。
    next_state.output.register_file_wvalid_o = input.EN_i;
    next_state.output.register_file_wdata_o = input.data_i;
    next_state.output.register_file_wzero_o = input.register_zero_i;
    next_state.output.register_file_wfirst_o = input.register_first_i;
    next_state.output.register_file_wlast_o = input.register_token_last_i;
    next_state.output.register_file_wwrptr_o = input.register_compact_wrptr_i;
    next_state.output.register_file_wcompact_o = input.register_compact_i;

    const bool rf_read_allowed =
        reuse_b ? control_stage7.core_state == CoreState::REUSE_LOAD
                : current_state.reuse_load || control_stage6.last_flow;
    const bool rf_read_started =
        reuse_b ? (control_stage7.core_state == CoreState::REUSE_LOAD &&
                   current_state.delayed_core_state != CoreState::REUSE_LOAD)
                : ((control_stage7.core_state == CoreState::TRANSPOSE_LOAD &&
                    current_state.delayed_core_state != CoreState::TRANSPOSE_LOAD) ||
                   (input_started && !current_state.delayed_last_flow) ||
                   (current_state.bias_output_valid && !input.pw_mode_i));
    next_state.last_instruction_read_trigger =
        current_state.delayed_last_instruction_rise && config.flow_count != 1;
    next_state.rf_read_trigger =
        (rf_read_started ||
         (current_state.last_instruction_read_trigger && !config.convolution_reuse)) &&
        rf_read_allowed;
    next_state.delayed_input_switch = control_stage7.input_switch;

    const unsigned shifts_per_flow =
        config.kernel_size == 3 ? 9
        : config.kernel_size == 5 ? 25
        : config.kernel_size == 7 ? 49 : 32;
    const bool shift_valid = current_state.shift_count != 0 || shifter_output.data_valid_o;
    const bool shift_flow_finished = current_state.shift_count == shifts_per_flow - 1;
    if (shift_flow_finished)
        next_state.shift_count = 0;
    else if (shift_valid)
        next_state.shift_count = (current_state.shift_count + 1U) & 63U;

    // 261-299 行对应输出计数状态机。
    switch (current_state.output_state) {
        case OutState::NO_INPUT:
            if (!transpose_enabled && input.data_last_i)
                next_state.output_state = OutState::TWO_INPUT;
            else if ((input_started && !config.convolution_reuse) ||
                     (transpose_enabled && config.convolution_reuse && input.data_last_i))
                next_state.output_state = OutState::ONE_INPUT;
            break;

        case OutState::ONE_INPUT:
            if (current_state.last_instruction_rise)
                next_state.output_state = OutState::NO_INPUT;
            else if (config.convolution_reuse && current_state.reuse_load &&
                     control_stage7.core_state == CoreState::REUSE_LOAD &&
                     current_state.delayed_core_state == CoreState::TRANSPOSE_LOAD)
                next_state.output_state = OutState::TWO_INPUT;
            break;

        case OutState::TWO_INPUT:
            if (current_state.last_instruction_rise && config.convolution_reuse)
                next_state.output_state = OutState::NO_INPUT;
            else if (!transpose_enabled && !reuse_enabled && input.data_last_i)
                next_state.output_state = OutState::ONE_INPUT;
            break;
    }

    // 327-352 行对应 INT16 PW 数据拼接，使用当前的卷积核和移位配置。
    const bool int16_pointwise = (input.conv_kernal_i & 7U) == 1 && input.shift_flag_i;
    std::array<uint8_t, 64> combined_data{};
    std::copy(
        current_state.delayed_data.begin(), current_state.delayed_data.end(),
        combined_data.begin());
    std::copy(input.data_i.begin(), input.data_i.end(), combined_data.begin() + 32);

    const auto equalSwitchBits = [](uint8_t input_switch) {
        return (input_switch & 1U) == ((input_switch >> 1) & 1U);
    };
    if (!equalSwitchBits(control_stage7.input_switch) || !int16_pointwise ||
        current_state.delayed_last_flow)
        next_state.combine_valid = false;
    else if (input.EN_i)
        next_state.combine_valid = !current_state.combine_valid;
    if (current_state.combine_valid && int16_pointwise)
        next_state.combined_data = combined_data;
    next_state.combined_byte_select = current_state.combine_valid;
    next_state.delayed_combined_byte_select = current_state.combined_byte_select;
    next_state.direct_operand_data = current_state.twice_delayed_data;
    if (int16_pointwise && equalSwitchBits(current_state.delayed_input_switch))
        for (unsigned byte_index = 0; byte_index < 32; ++byte_index)
            next_state.direct_operand_data[byte_index] =
                current_state.combined_data[
                    2 * byte_index + unsigned(current_state.delayed_combined_byte_select)];

    // 355-382 行对应输出流水线和仲裁。
    next_state.output_pipe[0] = {
        current_state.delayed_data_enable, current_state.delayed_data_last,
        current_state.delayed_last_flow, current_state.delayed_input_switch};
    next_state.output_pipe[1] = current_state.output_pipe[0];
    next_state.delayed_output_state = current_state.output_state;
    next_state.no_input = current_state.delayed_output_state == OutState::NO_INPUT;
    next_state.one_input = current_state.delayed_output_state == OutState::ONE_INPUT;
    next_state.select_a_input = !(current_state.delayed_input_switch & 1U);

    const bool direct_a_enabled = current_state.select_a_input && current_state.one_input;
    const bool direct_b_enabled = !current_state.select_a_input && !current_state.no_input;
    if (reuse_b && input_started &&
        (control_stage7.core_state == CoreState::TRANSPOSE_LOAD ||
         control_stage7.core_state == CoreState::TRANSPOSE_CLIP))
        next_state.external_b_active = true;
    // 窄位模式预加载 B 时携带 RTL 的最后一拍标记。
    // 根据 REGISTER_DELAY-1 级的标记结束该数据流。宽位模型只用一个终止地址。
    else if (current_state.external_b_active &&
             (config.shift_flag ? current_state.output_pipe[1].data_last
                                : current_state.output_pipe[0].data_last))
        next_state.external_b_active = false;

    const bool bias_valid =
        (config.pe_work_mode == 1 || input.pw_mode_i) &&
        current_state.bias_valid_pipe[0] && !current_state.bias_valid_pipe[1];
    const bool bias_pipeline_active =
        current_state.bias_valid_pipe[2] || current_state.bias_valid_pipe[3];
    next_state.bias_valid_pipe[0] = input.EN_i && current_state.delayed_last_flow;
    for (unsigned stage = 1; stage < 4; ++stage)
        next_state.bias_valid_pipe[stage] = current_state.bias_valid_pipe[stage - 1];
    next_state.bias_output_valid = bias_valid;

    // 410-472 行对应数据选择和最终输出寄存。
    auto &next_output = next_state.output;
    const auto &output_stage = current_state.output_pipe[1];
    next_output.data_A_o = {};
    next_output.data_A_valid_o = false;
    next_output.data_A_last_o = false;
    if (reuse_b) {
        next_output.data_A_o = current_state.direct_operand_data;
        next_output.data_A_valid_o =
            current_state.external_b_active && output_stage.data_enable;
        next_output.data_A_last_o =
            current_state.external_b_active && output_stage.data_last;
    }
    else if (config.convolution_reuse) {
        next_output.data_A_o = shifter_output.data_o;
        next_output.data_A_valid_o =
            input.pw_mode_i ? shifter_output.data_valid_o : shift_valid;
        next_output.data_A_last_o = shift_flow_finished;
    }
    else if (direct_a_enabled) {
        next_output.data_A_o = current_state.direct_operand_data;
        next_output.data_A_valid_o = output_stage.data_enable;
        next_output.data_A_last_o = output_stage.data_last;
    }

    next_output.data_B_o = {};
    next_output.data_B_valid_o = false;
    next_output.data_B_last_o = false;
    if (reuse_b && current_state.reuse_load) {
        next_output.data_B_o = shifter_output.data_o;
        next_output.data_B_valid_o = shift_valid;
        next_output.data_B_last_o = shift_flow_finished;
    }
    else if (direct_b_enabled) {
        next_output.data_B_o = current_state.direct_operand_data;
        next_output.data_B_valid_o = !bias_pipeline_active && output_stage.data_enable;
        next_output.data_B_last_o = output_stage.data_last;
    }

    next_output.data_C_o = {};
    next_output.data_C_valid_o = bias_valid;
    if (bias_valid) {
        if (config.register_mode == 2)
            for (unsigned lane = 0; lane < 32; ++lane) {
                next_output.data_C_o[2 * lane] = input.data_i[30];
                next_output.data_C_o[2 * lane + 1] = input.data_i[31];
            }
        else
            next_output.data_C_o = combined_data;
    }

    next_output.input_switch_o = output_stage.input_switch;
    next_output.last_flow_time_o = output_stage.last_flow;

    shifter.clock(shifter_input);
    current_state = next_state;
}

}
}
