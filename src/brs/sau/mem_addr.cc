#include "brs/sau/mem_addr.hh"

namespace gem5
{
namespace brs
{

void MemAddr::reset()
{
    current = MemAddrState{};
}

// SA_CORE 将 ADDR_DELAY 设为 2，mem_addr 将 PADDING 设为 0。
MemAddr::CombSignals MemAddr::calcControl(const MemAddrInput &input) const
{
    using CoreState = registerfile_state_e;
    CombSignals signals{};
    const bool b_reuse = current.reuse_mode == 2;
    const bool select_vertical = (input.input_switch & 1U) != 0;

    // 对应 RTL 324 行。last_flow_time 上升沿触发偏置读取。
    signals.bias_start =
        !current.last_flow_time_d1 && input.last_flow_time &&
        (current.pe_work_mode == 1 || (input.pw_mode_i && current.bias_address != 0));

    // 对应 RTL 83-102 行。启动下一轮纵向遍历。
    const bool b_reuse_preload_start =
        b_reuse && ((input.core_state == CoreState::TRANSPOSE_LOAD &&
                     current.core_state_delay != CoreState::TRANSPOSE_LOAD) ||
                    (input.core_state == CoreState::TRANSPOSE_CLIP &&
                     current.core_state_delay != CoreState::TRANSPOSE_CLIP));
    const bool next_rdaddr_start =
        !b_reuse && input.core_state != CoreState::TRANSPOSE_LOAD &&
        (current.rdaddr_last_d1 || (current.core_state_delay == CoreState::TRANSPOSE_LOAD &&
                                    input.core_state != CoreState::TRANSPOSE_LOAD));
    const bool load_state = input.core_state == CoreState::REUSE_LOAD ||
                            input.core_state == CoreState::TRANSPOSE_CLIP ||
                            input.core_state == CoreState::FIRST_LOAD;
    const bool flow_wait = current.state == addr_state_e::WAIT_TRIG &&
                           current.next_step_type == wait_type_e::STEP_FLOW;
    signals.flow_start_request =
        ((next_rdaddr_start && load_state) || b_reuse_preload_start ||
         (current.load_start_flag_d && !b_reuse) || current.flow_start_pending) &&
        !signals.bias_start;
    signals.vertical_cnt_start =
        signals.flow_start_request && !(flow_wait && input.hold_flow_start);

    // 对应 RTL 376、379-382 行。完成反馈由组合逻辑产生。
    signals.test_cnt_clear = (current.test_cnt == WAIT_NUM - 1 && current.test_cnt_valid) ||
                             current.last_flow_time_d1;
    const bool data_last_case = input.core_state == CoreState::REGISTER_LOAD
                                    ? input.register_rdaddr_last
                                : (b_reuse || select_vertical) ? current.vertical_cnt_last
                                                               : input.register_rdaddr_last;
    signals.load_done_flag =
        current.test_cnt_valid
            ? (signals.test_cnt_clear && (data_last_case || !(input.register_rdaddr_valid ||
                                                              current.vertical_cnt_valid)))
            : data_last_case;

    return signals;
}

MemAddrOutput MemAddr::evaluate(const MemAddrInput &input) const
{
    MemAddrOutput output{};
    output.sram_mem_addr = current.mem_addr;
    output.sram_rd_enable = current.rd_enable;
    output.sram_rdaddr_last = current.rdaddr_last;
    output.pw_zero_token_o = current.pw_zero_token_o;
    output.load_done_flag = calcControl(input).load_done_flag;

    return output;
}

void MemAddr::clock(const MemAddrInput &input)
{
    MemAddrState next = current;
    const CombSignals signals = calcControl(input);
    using CoreState = registerfile_state_e;

    // 对应 RTL 61-67、325、328-338 行。信号延迟一拍。
    next.core_state_delay = input.core_state;
    next.load_start_flag_d = input.load_start_flag;
    if (input.start || signals.vertical_cnt_start)
        next.flow_start_pending = false;
    else if (input.hold_flow_start && signals.flow_start_request &&
             current.state == addr_state_e::WAIT_TRIG &&
             current.next_step_type == wait_type_e::STEP_FLOW)
        next.flow_start_pending = true;
    next.rdaddr_last_d1 = signals.load_done_flag;
    next.last_flow_time_d1 = input.last_flow_time;
    next.bias_addition = signals.bias_start;
    if (input.start) {
        next.bias_address = input.bias_address_i;
        next.pe_work_mode = input.pe_work_mode_i & 3U;
    }

    // RTL mem_addr.sv:64,147-153
    next.start_d1 = input.start;
    if (input.start) {
        next.reuse_mode = input.reuse_mode_i & 0x03U;
        next.step_x_bytes = uint32_t(input.register_x_step_i) << 5;
        next.mul_y_x_reg = input.register_y_step_i;
        next.mul_f_y_reg = uint32_t(input.register_flow_step_i) * input.register_y_step_i;
        next.ins_step_tmp = input.register_ins_step_i;
    }

    // RTL mem_addr.sv:154-165: 读取上一拍的中间寄存器
    if (current.start_d1) {
        next.step_y_bytes = input.pw_mode_i ? input.pw_weight_stride_i
                                            : (uint32_t(current.mul_y_x_reg) << 5);
        next.step_f_bytes = uint32_t(current.mul_f_y_reg) << 5;
        if ((input.conv_kernal_i & 0x07U) != 0) {
            next.step_i_bytes = (uint32_t(current.ins_step_tmp) * current.mul_f_y_reg) << 5;
        }
        else if (current.reuse_mode == 2) {
            next.step_i_bytes = uint32_t(current.ins_step_tmp) * current.step_x_bytes;
        }
        else {
            next.step_i_bytes = uint32_t(current.ins_step_tmp) << 5;
        }
    }

    // 对应 RTL 217-317 行。遍历状态机在进入最后一个 Y 行时可提前退出。
    next.last_load_done_flag = false;
    // 两条 RUNNING 完成分支共用的收尾逻辑。
    auto finishRound = [&](bool clear_counters_on_completion) {
        next.vertical_cnt_last = true;
        if (current.cnt_f == current.f_limit_m1 && current.cnt_i == current.i_limit_m1) {
            next.state = addr_state_e::DONE;
            if (clear_counters_on_completion) {
                next.cnt_x = next.cnt_y = next.cnt_f = next.cnt_i = 0;
                next.last_load_done_flag = true;
            }
        }
        else if (current.cnt_f == current.f_limit_m1) {
            next.state = addr_state_e::WAIT_TRIG;
            next.next_step_type = wait_type_e::STEP_INS;
        }
        else {
            next.state = addr_state_e::WAIT_TRIG;
            next.next_step_type = wait_type_e::STEP_FLOW;
        }
    };

    // mem_addr.sv raises vertical_cnt_last after reaching the last X
    // on a single row. Both direct and reused B hold that address
    // for one more read while RUNNING transitions to DONE/WAIT_TRIG.
    const bool single_row_b_preload = current.y_limit_m1 == 0 &&
        (current.reuse_mode == 0 || !input.shift_flag_i);
    const bool use_corrected_traversal =
        !single_row_b_preload && corrected_traversal && !input.pw_mode_i &&
        input.conv_kernal_i == 0 && (current.reuse_mode == 0 || current.reuse_mode == 2);

    switch (current.state) {
        case addr_state_e::IDLE:
            if (input.start) {
                const unsigned x_burst_count = input.register_x_burst_i & 0x3FU;
                const unsigned y_cycle_count = input.register_y_cycle_i & 0x3FU;
                const unsigned flow_cycle_count = input.register_flow_cycle_i;
                const unsigned instruction_cycle_count = input.register_ins_cycle_i & 0x3FU;
                if (x_burst_count && y_cycle_count && flow_cycle_count &&
                    instruction_cycle_count) {
                    next.state = addr_state_e::WAIT_TRIG;
                    next.next_step_type = wait_type_e::STEP_NONE;
                    next.x_limit_m1 = x_burst_count - 1U;
                    next.y_limit_m1 = y_cycle_count - 1U;
                    next.f_limit_m1 = flow_cycle_count - 1U;
                    next.i_limit_m1 = instruction_cycle_count - 1U;
                    next.current_addr = next.row_start_addr = next.flow_start_addr =
                        next.ins_start_addr = input.register_base_addr_i;
                    next.cnt_x = next.cnt_y = next.cnt_f = next.cnt_i = 0;
                }
                else {
                    next.last_load_done_flag = true;
                }
            }
            break;

        case addr_state_e::WAIT_TRIG:
            next.vertical_cnt_last = false;
            next.vertical_cnt_valid = false;
            if (signals.vertical_cnt_start) {
                next.state = addr_state_e::RUNNING;
                next.vertical_cnt_valid = true;
                next.cnt_x = next.cnt_y = 0;
                if (current.next_step_type == wait_type_e::STEP_FLOW) {
                    next.cnt_f = static_cast<uint8_t>(current.cnt_f + 1U);
                    next.flow_start_addr = next.row_start_addr = next.current_addr =
                        current.flow_start_addr + current.step_f_bytes;
                }
                else if (current.next_step_type == wait_type_e::STEP_INS) {
                    next.cnt_f = 0;
                    next.cnt_i = (current.cnt_i + 1U) & 0x3FU;
                    next.ins_start_addr = next.flow_start_addr = next.row_start_addr =
                        next.current_addr = current.ins_start_addr + current.step_i_bytes;
                }
            }
            break;

        case addr_state_e::RUNNING:
            if (current.cnt_x < current.x_limit_m1) {
                next.cnt_x = (current.cnt_x + 1U) & 0x3FU;
                next.current_addr = current.current_addr + current.step_x_bytes;
            }
            else if (current.cnt_y < current.y_limit_m1) {
                next.cnt_x = 0;
                next.cnt_y = (current.cnt_y + 1U) & 0x3FU;
                next.row_start_addr = next.current_addr =
                    current.row_start_addr + current.step_y_bytes;
                if (!use_corrected_traversal && current.cnt_y == current.y_limit_m1 - 1U) {
                    finishRound(false);
                }
            }
            else {
                finishRound(true);
            }
            break;

        case addr_state_e::DONE:
            next.vertical_cnt_last = false;
            next.vertical_cnt_valid = false;
            next.state = addr_state_e::IDLE;
            break;

        default:
            next.state = addr_state_e::IDLE;
            break;
    }

    // 功能修正会在最后一个地址写入地址寄存器时设置末地址标记，
    // 避免在进入最后一个 Y 行时提前标记。随后由 DONE/WAIT 消费一次。
    // 修正路径使用下一状态的循环下标，包括新一轮 Flow/Ins。
    if (use_corrected_traversal && next.state == addr_state_e::RUNNING &&
        next.cnt_x == next.x_limit_m1 && next.cnt_y == next.y_limit_m1) {
        next.vertical_cnt_last = true;
        if (next.cnt_f == next.f_limit_m1 && next.cnt_i == next.i_limit_m1) {
            next.state = addr_state_e::DONE;
        }
        else {
            next.state = addr_state_e::WAIT_TRIG;
            next.next_step_type = next.cnt_f == next.f_limit_m1 ? wait_type_e::STEP_INS
                                                                : wait_type_e::STEP_FLOW;
        }
    }

    // 对应 RTL 343-365 行。输出寄存器采样沿前内部地址和 valid/last。
    if (signals.bias_start || current.bias_addition) {
        next.mem_addr = current.bias_address + (uint32_t(current.bias_addition) << 5);
        next.rd_enable = true;
        next.pw_zero_token_o = false;
        next.rdaddr_last = false;
    }
    else if (input.core_state != CoreState::IDLE &&
             ((input.input_switch & 1U) || current.reuse_mode == 2)) {
        const bool pw_zero = input.pw_mode_i && current.cnt_y >= input.pw_channels_i;
        next.mem_addr = current.current_addr;
        next.rd_enable = current.vertical_cnt_valid && !pw_zero;
        next.pw_zero_token_o = current.vertical_cnt_valid && pw_zero;
        next.rdaddr_last = current.vertical_cnt_last;
    }
    else {
        next.mem_addr = 0;
        next.rd_enable = false;
        next.pw_zero_token_o = false;
        next.rdaddr_last = false;
    }

    // 对应 RTL 374-378 行。FFLARNC 中清零优先于加载。
    if (signals.test_cnt_clear) {
        next.test_cnt = 0;
        next.test_cnt_valid = false;
    }
    else {
        if (signals.vertical_cnt_start) {
            next.test_cnt_valid = true;
        }
        if (current.test_cnt_valid) {
            next.test_cnt = (current.test_cnt + 1U) & 0x3FU;
        }
    }

    current = next;
}

} // namespace brs
} // namespace gem5
