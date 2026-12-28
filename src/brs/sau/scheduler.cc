#include "brs/sau/scheduler.hh"

namespace gem5
{
namespace brs
{

namespace
{

// 计算 D_OUT 阶段的退出条件
bool calcDOutCond(const SchedulerState &current, const SchedulerInput &input)
{
    const bool b_reuse_mode = (input.reuse_mode_i & 0x03U) == 2U;
    const bool keep_mode = (input.sa_flowmode_i & 2U) != 0;
    const bool shift_mode = input.shift_flag_i;
    const bool update_finished_seen =
        input.update_finished || current.update_finished_pending;
    const bool multi_ins_b_reuse = b_reuse_mode && (input.ins_times_i & 0x3FU) > 1U;

    const bool update_or_early_exit =
        ((input.conv_kernal_i & 7U) >= 3U)
            ? input.update_finished
            : ((current.last_ins_flag_o || multi_ins_b_reuse)
                   ? update_finished_seen
                   : (!shift_mode && (input.flow_times_i & 0x3FU) != 1U && !keep_mode));
    const bool update_or_write_finished = input.update_finished || input.write_finished;

    return update_or_early_exit || update_or_write_finished;
}

}

void Scheduler::reset()
{
    current = SchedulerState{};
}

SchedulerOutput Scheduler::evaluate(const SchedulerInput &input) const
{
    SchedulerOutput output{};

    // 组合连接：读取当前寄存器状态
    output.core_state_o = current.cur_state;
    output.input_switch_o = current.input_switch;
    output.last_flow_time_o = current.last_flow_time;
    output.last_ins_time_o = current.last_ins_time;

    // 寄存器输出
    output.last_ins_time_clear_o = current.last_ins_time_clear_o;
    output.last_ins_flag_o = current.last_ins_flag_o;
    output.next_execute_start = current.next_execute_start;
    output.crossbar_done = current.crossbar_done;

    // 命令结束组合逻辑
    const bool keep_mode = (input.sa_flowmode_i & 2U) != 0;
    const bool d_out_complete = calcDOutCond(current, input);

    if (current.cur_state == registerfile_state_e::REGISTER_UNLOAD &&
        input.write_finished) {
        output.flow_end_o = true;
    }
    else if (current.cur_state == registerfile_state_e::D_OUT &&
             current.cur_ins_state == ins_state_e::INS_DONE && keep_mode &&
             d_out_complete) {
        output.flow_end_o = true;
    }

    return output;
}

void Scheduler::clock(const SchedulerInput &input)
{
    SchedulerState next = current;

    // 1. 组合逻辑：模式与循环终点
    const unsigned reuse_mode = input.reuse_mode_i & 0x03U;
    const unsigned trans_mode = input.trans_mode_i & 0x03U;
    const unsigned flow_times_i = input.flow_times_i & 0x3FU;
    const unsigned ins_times = input.ins_times_i & 0x3FU;
    const bool b_reuse_mode = reuse_mode == 2;
    const bool trans_flag = trans_mode != 0;
    const bool conv_reuse_flag = true;
    const bool data_last = b_reuse_mode ? input.reuse_load_done_flag : input.load_done_flag;
    const unsigned flow_times =
        (!b_reuse_mode && current.cur_ins_state == ins_state_e::FIRST_INS)
            ? flow_times_i
            : ((flow_times_i - 1U) & 0x7FU);

    // 新增：执行模式与 D_OUT 条件
    const bool reuse_flag = reuse_mode != 0;
    const bool execute_flag =
        ((current.input_switch & 1U) ^ ((current.input_switch >> 1) & 1U)) != 0;
    const bool conv_mode = reuse_flag && execute_flag;
    const bool keep_mode = (input.sa_flowmode_i & 2U) != 0;
    const bool d_out_complete = calcDOutCond(current, input);

    // 2. 启动和反馈寄存器
    next.ins_valid = input.start;
    next.data_last_d = data_last;
    next.conv_reuse_flag_reg = conv_reuse_flag;

    // 3. 转置加载计数器
    const bool transload_state_cnt_valid =
        current.cur_state == registerfile_state_e::TRANSPOSE_LOAD;
    const bool transload_state_cnt_clear = current.transload_state_cnt == SA_SIZE - 1;

    if (transload_state_cnt_clear || input.start) {
        next.transload_state_cnt = 0;
    }
    else if (transload_state_cnt_valid) {
        next.transload_state_cnt = (current.transload_state_cnt + 1U) & (SA_SIZE - 1U);
    }

    // 4. 内外层循环计数条件（全部读取旧值）
    const bool flow_times_cnt_clear = (current.flow_times_cnt == flow_times) && data_last;
    const bool flow_times_cnt_valid = data_last && !current.last_ins_time;
    const bool ins_times_cnt_clear =
        (current.ins_times_cnt == ins_times - 1U) && flow_times_cnt_clear;

    // Flow 计数器
    if (flow_times_cnt_clear) {
        next.flow_times_cnt = 0;
    }
    else if (flow_times_cnt_valid) {
        next.flow_times_cnt = (current.flow_times_cnt + 1U) & 0x7FU;
    }

    // Instruction 计数器
    if (ins_times_cnt_clear) {
        next.ins_times_cnt = 0;
    }
    else if (flow_times_cnt_clear) {
        next.ins_times_cnt = (current.ins_times_cnt + 1U) & 0x7FU;
    }

    // 5. 循环完成标记
    if (input.last_flow_time_clear_i) {
        next.last_ins_time = false;
    }
    else if (ins_times_cnt_clear) {
        next.last_ins_time = true;
    }

    next.last_flow_time_valid = flow_times_cnt_clear;
    next.last_ins_time_clear_o = ins_times_cnt_clear;

    // 6. Instruction 状态机
    switch (current.cur_ins_state) {
        case ins_state_e::INS_IDLE:
            if (current.ins_valid) {
                next.cur_ins_state = ins_state_e::FIRST_INS;
            }
            break;

        case ins_state_e::FIRST_INS:
            if (ins_times_cnt_clear) {
                next.cur_ins_state = ins_state_e::INS_DONE;
            }
            else if (d_out_complete && current.cur_state == registerfile_state_e::D_OUT) {
                next.cur_ins_state = ins_state_e::INS_LOOP;
            }
            break;

        case ins_state_e::INS_LOOP:
            if (ins_times_cnt_clear) {
                next.cur_ins_state = ins_state_e::INS_DONE;
            }
            break;

        case ins_state_e::INS_DONE:
            if (d_out_complete && current.cur_state == registerfile_state_e::D_OUT) {
                next.cur_ins_state = ins_state_e::INS_IDLE;
            }
            break;
    }

    // 7. 核心状态机
    const bool flow_end_o = evaluate(input).flow_end_o;

    switch (current.cur_state) {
        case registerfile_state_e::IDLE:
            if (current.ins_valid && conv_reuse_flag) {
                next.cur_state = registerfile_state_e::REGISTER_LOAD;
            }
            else if (current.cur_ins_state == ins_state_e::INS_LOOP) {
                next.cur_state = registerfile_state_e::REUSE_LOAD;
            }
            break;

        case registerfile_state_e::REGISTER_LOAD:
            if (trans_flag && input.register_load_done_flag) {
                next.cur_state = registerfile_state_e::TRANSPOSE_LOAD;
            }
            else if (current.conv_reuse_flag_reg && input.register_load_done_flag) {
                next.cur_state = registerfile_state_e::REUSE_LOAD;
            }
            break;

        case registerfile_state_e::TRANSPOSE_LOAD:
            if (b_reuse_mode ? input.load_done_flag
                             : (transload_state_cnt_clear || data_last)) {
                next.cur_state = registerfile_state_e::REUSE_LOAD;
            }
            break;

        case registerfile_state_e::TRANSPOSE_CLIP:
            if (b_reuse_mode && input.load_done_flag) {
                next.cur_state = registerfile_state_e::REUSE_LOAD;
            }
            else if (flow_times_cnt_clear) {
                next.cur_state = registerfile_state_e::D_OUT;
            }
            else if (conv_mode && data_last) {
                next.cur_state = registerfile_state_e::REUSE_LOAD;
            }
            break;

        case registerfile_state_e::FIRST_LOAD:
            if (flow_times_cnt_clear) {
                next.cur_state = registerfile_state_e::D_OUT;
            }
            else if (conv_mode && data_last) {
                next.cur_state = registerfile_state_e::REUSE_LOAD;
            }
            break;

        case registerfile_state_e::REUSE_LOAD:
            if (flow_times_cnt_clear) {
                next.cur_state = registerfile_state_e::D_OUT;
            }
            else if (b_reuse_mode && data_last) {
                next.cur_state = registerfile_state_e::TRANSPOSE_CLIP;
            }
            else if (current.flow_times_cnt == flow_times - 1U && data_last && trans_flag) {
                if (ins_times == 1U || current.ins_times_cnt == ins_times - 1U) {
                    next.cur_state = registerfile_state_e::FIRST_LOAD;
                }
                else {
                    next.cur_state = registerfile_state_e::TRANSPOSE_CLIP;
                }
            }
            break;

        case registerfile_state_e::D_OUT:
            if (current.cur_ins_state == ins_state_e::INS_DONE && d_out_complete) {
                if (keep_mode) {
                    next.cur_state = registerfile_state_e::IDLE;
                    ;
                }
                else {
                    next.cur_state = registerfile_state_e::REGISTER_UNLOAD;
                }
            }
            else if (current.cur_ins_state == ins_state_e::FIRST_INS &&
                     !ins_times_cnt_clear && d_out_complete) {
                next.cur_state = b_reuse_mode ? registerfile_state_e::TRANSPOSE_CLIP
                                              : registerfile_state_e::REUSE_LOAD;
            }
            else if (current.cur_ins_state == ins_state_e::INS_LOOP && d_out_complete) {
                next.cur_state = b_reuse_mode ? registerfile_state_e::TRANSPOSE_CLIP
                                              : registerfile_state_e::REUSE_LOAD;
            }
            break;

        case registerfile_state_e::REGISTER_UNLOAD:
            if (input.write_finished) {
                next.cur_state = registerfile_state_e::IDLE;
            }
            break;

        default:
            next.cur_state = registerfile_state_e::IDLE;
            break;
    }

    // 8. 保存提前到达的完成反馈
    if (input.start ||
        (current.cur_state == registerfile_state_e::D_OUT && d_out_complete)) {
        next.update_finished_pending = false;
    }
    else if (input.update_finished) {
        next.update_finished_pending = true;
    }

    // 9. 循环标记与下一轮启动
    const bool next_execute_trigger =
        ((trans_mode & 1U) && current.ins_times_cnt == 0)
            ? (transload_state_cnt_clear &&
               current.cur_state == registerfile_state_e::TRANSPOSE_LOAD)
            : (d_out_complete && current.cur_state == registerfile_state_e::D_OUT);
    const bool next_execute_start_flag = (current.cur_ins_state == ins_state_e::FIRST_INS ||
                                          current.cur_ins_state == ins_state_e::INS_LOOP) &&
                                         next_execute_trigger;

    next.next_execute_start = next_execute_start_flag;

    if (current.next_execute_start || flow_end_o) {
        next.last_flow_time = false;
    }
    else if (current.last_flow_time_valid) {
        next.last_flow_time = true;
    }

    const bool keep_mode_done =
        keep_mode && current.cur_state == registerfile_state_e::D_OUT &&
        current.cur_ins_state == ins_state_e::INS_DONE && d_out_complete;
    const bool last_ins_flag =
        current.cur_state == registerfile_state_e::D_OUT &&
        current.ins_times_cnt == ins_times - 1U &&
        (current.cur_ins_state == ins_state_e::INS_LOOP ||
         (current.cur_ins_state == ins_state_e::INS_DONE && ins_times == 1U) ||
         (current.cur_ins_state == ins_state_e::FIRST_INS && ins_times > 1U &&
          d_out_complete));

    if (input.write_finished || keep_mode_done) {
        next.last_ins_flag_o = false;
    }
    else if (last_ins_flag) {
        next.last_ins_flag_o = true;
    }

    // 10. 输入切换寄存器（根据沿前状态更新）
    switch (current.cur_state) {
        case registerfile_state_e::IDLE:
            next.input_switch =
                (trans_mode == 2U || (trans_mode == 0U && b_reuse_mode)) ? 3U : 0U;
            break;

        case registerfile_state_e::FIRST_LOAD:
        case registerfile_state_e::REGISTER_LOAD:
            if (current.data_last_d && !conv_mode) {
                next.input_switch = current.input_switch ^ 1U;
            }
            break;

        case registerfile_state_e::TRANSPOSE_LOAD:
            break;

        case registerfile_state_e::TRANSPOSE_CLIP:
            if (b_reuse_mode) {
                next.input_switch = 0;
            }
            break;

        case registerfile_state_e::REUSE_LOAD:
            if (current.conv_reuse_flag_reg) {
                next.input_switch = 1;
            }
            else if (trans_mode != 0U && trans_mode != reuse_mode) {
                const unsigned input_switch_high_bit = (~trans_mode) & 1U;
                next.input_switch =
                    (input_switch_high_bit << 1) |
                    (input_switch_high_bit ^ static_cast<unsigned>(current.last_flow_time));
            }
            break;

        case registerfile_state_e::D_OUT:
            if (flow_end_o) {
                next.input_switch = 0;
            }
            break;

        default:
            next.input_switch = 0;
            break;
    }

    // 11. Crossbar 完成反馈寄存器
    next.crossbar_done = flow_end_o;

    current = next;
}

} // namespace brs
} // namespace gem5
