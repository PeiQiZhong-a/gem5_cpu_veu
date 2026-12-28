#include "brs/sau/sa_feeder.hh"

#include <stdexcept>
#include <algorithm>

namespace gem5
{
namespace brs
{
namespace
{

int8_t signedByte(uint8_t byte)
{
    return static_cast<int8_t>(byte < 128 ? int(byte) : int(byte) - 256);
}
}

void SaFeeder::reset()
{
    engine = SaEngine{};
    engine.reset();
    delayed_feeder_output = {};
    for (auto &transposer : input_transposers)
        transposer.reset();
    latched_transpose_mode = loaded_input_rows = 0;
    bank_state = {};
    share_high = t1_output_owned = false;
    wideMulti = false;
    highBank = loadBank = -1;
    frameTag = {{-1, -1}};
    loadTokens = consumeTokens = 0;
    refillHold = false;
    refillTarget = firstComputeTarget = priorOutputTarget = peFinishedFrames =
        issuedUpdates = 0;
    TransposerInput clear{};
    clear.clear = true;
    result_transposer.clock(clear);
    result_high_transposer.clock(clear);
    output = {};
    input_pairs = received_result_rows = 0;
    bias = {};
    bias_valid = false;
    convolution = pointwise = expect_bias = keep_mode = retained = false;
    tokens_per_flow = 32;
    active = result_transpose = false;
    output_state = {};
    result_cutbit = 0;
}

void SaFeeder::clock(const FeederOutput &feeder_output,
                     bool start_command,
                     uint8_t cutbit,
                     bool transpose_output,
                     unsigned flows_per_instruction,
                     unsigned kernel_size,
                     bool has_bias,
                     bool retain_accumulators,
                     unsigned register_mode,
                     unsigned input_transpose_mode,
                     unsigned instruction_count,
                     unsigned reuse_mode,
                     bool wide_mode_enabled,
                     bool last_instruction_flag,
                     bool candidate_routing,
                     bool resource_refill,
                     bool single_row_b)
{
    if (start_command) {
        if (active)
            throw std::logic_error("SA feeder: overlapping tile not supported");
        if (flows_per_instruction == 0 || flows_per_instruction > (kernel_size ? 63U : 8U))
            throw std::invalid_argument("SA feeder: flow count out of range");
        if (!retained)
            reset();
        else {
            if (!canContinue(kernel_size, register_mode, input_transpose_mode,
                             wide_mode_enabled))
                throw std::invalid_argument(
                    "SA feeder: retained state requires same kernel mode");
            delayed_feeder_output = {};
            output = {};
            input_pairs = received_result_rows = 0;
            bias = {};
            bias_valid = false;
            output_state = {};
            // RTL 每次收到 ins_valid 时都会清空输入转置器，即使 PE 累加器保留原值。
            for (auto &transposer : input_transposers) {
                transposer.reset();
            }
            loaded_input_rows = 0;
            bank_state = {};
        }
        // 双指令、单 flow 的 A 复用路径会重放同一个 tile。
        // 沿用 RTL 的输入 bank 和更新状态机。
        // 计算结果的高字节随低字节一起传递，无须占用输入 bank。
        const bool replay_a = wide_mode_enabled && kernel_size == 0 &&
                              flows_per_instruction == 1 && instruction_count == 2 &&
                              input_transpose_mode == 1 && reuse_mode == 1;
        wideMulti =
            !replay_a && wide_mode_enabled && candidate_routing && instruction_count > 1 &&
            (input_transpose_mode == 1 || input_transpose_mode == 2) && kernel_size == 0;
        highBank = loadBank = -1;
        frameTag = {{-1, -1}};
        loadTokens = consumeTokens = 0;
        refillHold = false;
        refillTarget = firstComputeTarget = priorOutputTarget = peFinishedFrames =
            issuedUpdates = 0;
        update_state = SaUpdateState::First;
        last_ins_d = false;
        wide_mode = wide_mode_enabled;
        share_high = wide_mode_enabled && candidate_routing && !replay_a;
        t1_output_owned = false;
        shift_ctl = false;
        previous_compute_enable = false;
        keep_mode = retain_accumulators;
        retained = false;
        retained_kernel = kernel_size;
        latched_register_mode = register_mode;
        latched_transpose_mode = input_transpose_mode;
        latched_reuse_mode = reuse_mode;
        active_instruction_count = instruction_count;
        completed_output_frames = 0;
        flow_count = flows_per_instruction;
        convolution = kernel_size >= 3;
        pointwise = kernel_size == 1;
        expect_bias = convolution || (pointwise && has_bias);
        tokens_per_flow = convolution ? kernel_size * kernel_size : 32;
        active = true;
        result_cutbit = cutbit;
        result_transpose = transpose_output;
        return;
    }

    if (!active) {
        if (feeder_output.data_A_valid_o || feeder_output.data_B_valid_o ||
            feeder_output.data_C_valid_o)
            throw std::logic_error("SA feeder: unexpected data outside tile");
        output = {};
        if (retained) {
            SaEngineInput idle_engine_input{};
            idle_engine_input.flowMode = 2;
            engine.clock(idle_engine_input);
        }
        return;
    }

    const bool input_transpose = latched_transpose_mode == 1 || latched_transpose_mode == 2;
    const bool transpose_b = latched_transpose_mode == 2;
    const bool rtl_transpose_b = transpose_b && !candidate_routing;
    const bool multi_matmul = !convolution && !pointwise && active_instruction_count > 1;
    const auto previous_engine_output = engine.evaluate();
    const auto low_result_output = result_transposer.evaluate();
    const auto high_result_output =
        wideMulti
            ? (highBank >= 0 ? input_transposers[highBank].evaluate() : TransposerOutput{})
        : share_high
            ? (t1_output_owned ? input_transposers[1].evaluate() : TransposerOutput{})
            : result_high_transposer.evaluate();

    // 参见 RTL sa_feeder.sv 144-149、524-539 行。A/B 取寄存值，切换信号取当前值。
    SaEngineInput engine_input{};
    engine_input.registerMode = latched_register_mode;
    engine_input.calcCycles = tokens_per_flow * flow_count;
    engine_input.cutbit = result_cutbit;
    engine_input.calcMode = convolution ? 1 : 0;
    engine_input.biasAbove = bias;
    engine_input.pointwiseBias = pointwise;
    engine_input.flowMode = keep_mode ? 2 : 0;
    engine_input.shiftMode = wide_mode;
    engine_input.shiftCtl = shift_ctl;

    const auto t0_output = input_transposers[0].evaluate(),
               t1_output = input_transposers[1].evaluate();
    const bool execute_switch =
        ((feeder_output.input_switch_o & 1U) != ((feeder_output.input_switch_o >> 1) & 1U));
    const SaInputBankInput bank_input{
        t0_output.ready,
        t1_output.ready && !t1_output_owned,
        t0_output.ready_o,
        t1_output.ready_o && !t1_output_owned,
        (transpose_b ? delayed_feeder_output.data_B_valid_o
                     : delayed_feeder_output.data_A_valid_o) &&
            !delayed_feeder_output.last_flow_time_o,
        latched_reuse_mode == 2
            ? delayed_feeder_output.data_B_valid_o
            : (feeder_output.data_A_valid_o || feeder_output.data_B_valid_o),
        execute_switch,
        false,
        wide_mode,
        previous_engine_output.rowValid};
    auto bank_signals = evaluateSaInputBanks(bank_state, bank_input);
    if (wideMulti) {
        bank_signals = {};
        const bool consume_input =
            (latched_reuse_mode == 2
                 ? (delayed_feeder_output.data_A_valid_o ||
                    delayed_feeder_output.data_B_valid_o)
                 : (transpose_b ? delayed_feeder_output.data_A_valid_o
                                : delayed_feeder_output.data_B_valid_o)) &&
            execute_switch;
        if (frameTag[0] >= 0 && frameTag[0] == frameTag[1])
            throw std::logic_error("wide multi: duplicate frame ownership");
        if (highBank >= 0 && frameTag[highBank] >= 0)
            throw std::logic_error("wide multi: output bank owns input frame");
        if (refillHold && consume_input && consumeTokens >= firstComputeTarget)
            throw std::logic_error("overlap: next flow entered before refill release");
        if (consume_input && consumeTokens >= 32U * flow_count * active_instruction_count)
            throw std::logic_error("wide multi: extra compute token");
        if (consume_input) {
            const int compute_frame_tag = int(consumeTokens / 32);
            for (int bank_index = 0; bank_index < 2; ++bank_index)
                if (frameTag[bank_index] == compute_frame_tag && bank_index != highBank) {
                    if (!input_transposers[bank_index].evaluate().ready_o)
                        throw std::logic_error("wide multi: input frame not full");
                    bank_signals.select0 = bank_signals.read0 = bank_index == 0;
                    bank_signals.select1 = bank_signals.read1 = bank_index == 1;
                }
            if (!bank_signals.select0 && !bank_signals.select1)
                throw std::logic_error("wide multi: missing input frame");
        }
        if ((bank_input.loadRequest ||
             (resource_refill && (transpose_b ? delayed_feeder_output.data_B_valid_o
                                              : delayed_feeder_output.data_A_valid_o))) &&
            (latched_reuse_mode == 2 ||
             loadTokens < 32U * flow_count * active_instruction_count)) {
            if (loadTokens % 32 == 0) {
                loadBank = chooseWideInputBank(
                    frameTag[0] < 0 && highBank != 0 && t0_output.ready,
                    frameTag[1] < 0 && highBank != 1 && t1_output.ready,
                    previous_engine_output.rowValid);
                if (loadBank < 0)
                    throw std::logic_error("wide multi: no free input bank");
                frameTag[loadBank] = int(loadTokens / 32);
            }
            if (loadBank < 0 || loadBank == highBank ||
                frameTag[loadBank] != int(loadTokens / 32) ||
                !input_transposers[loadBank].evaluate().ready)
                throw std::logic_error("wide multi: input ownership");
            bank_signals.write0 = loadBank == 0;
            bank_signals.write1 = loadBank == 1;
            ++loadTokens;
        }
        if (consume_input) {
            ++consumeTokens;
            if (consumeTokens % 32 == 0)
                frameTag[bank_signals.select0 ? 0 : 1] = -1;
            if (consumeTokens > loadTokens)
                throw std::logic_error("wide multi: consume ahead of load");
        }
        if ((bank_signals.read0 && bank_signals.write0) ||
            (bank_signals.read1 && bank_signals.write1))
            throw std::logic_error("wide multi: simultaneous read/write on one input bank");
        const unsigned first_frame_tag = consumeTokens / 32, end_frame_tag =
                                                                 (loadTokens + 31) / 32;
        for (unsigned tag = first_frame_tag; tag < end_frame_tag; ++tag)
            if ((frameTag[0] == int(tag)) + (frameTag[1] == int(tag)) != 1)
                throw std::logic_error("wide multi: frame accounting");
        for (int tag : frameTag)
            if (tag >= 0 &&
                (unsigned(tag) < first_frame_tag || unsigned(tag) >= end_frame_tag))
                throw std::logic_error("wide multi: stale frame owner");
    }

    const bool select0 = bank_signals.select0, select1 = bank_signals.select1;
    const auto &selected_input_output = select0 ? t0_output : t1_output;
    // sa_feeder.sv drives EN_i_d even on a B-only tail. Keep the
    // experimental wide overlap's separate admission condition.
    const bool operand_valid = wideMulti && latched_reuse_mode != 2
        ? (transpose_b ? delayed_feeder_output.data_A_valid_o
                       : delayed_feeder_output.data_B_valid_o)
        : delayed_feeder_output.data_A_valid_o || delayed_feeder_output.data_B_valid_o;
    engine_input.enable = execute_switch && operand_valid;

    // 参见 RTL sa_feeder.sv 545-555 行。MATMUL 每收到一个有效 token 就切换，
    // CONV 只在一组使能结束的下降沿切换。
    if (convolution) {
        if (previous_engine_output.peFinish)
            shift_ctl = false;
        else if (wide_mode && previous_compute_enable && !engine_input.enable)
            shift_ctl = !shift_ctl;
    }
    else
        shift_ctl = wide_mode && !shift_ctl && engine_input.enable;
    previous_compute_enable = engine_input.enable;
    if (engine_input.enable && input_transpose && !rtl_transpose_b && !(select0 || select1))
        throw std::logic_error("SA feeder: compute without transposed bank");
    if (engine_input.enable && transpose_b && !rtl_transpose_b &&
        feeder_output.input_switch_o != 2)
        throw std::logic_error("ABTD: expected execution switch 10");

    // sa_feeder.sv:524-539. The mux remains driven while the last
    // operands propagate through the array, even after enable falls.
    if (execute_switch) {
        const bool left = feeder_output.input_switch_o == 1;
        const auto &a = delayed_feeder_output.data_A_o;
        const auto &b = delayed_feeder_output.data_B_o;
        const auto &direct = (delayed_feeder_output.input_switch_o & 2U) ? b : a;
        const RfBlock zero{};
        const auto &transposed = select0 || select1 ? selected_input_output.data : zero;
        const auto &selected = input_transpose ? transposed : direct;
        for (unsigned lane = 0; lane < 32; ++lane) {
            engine_input.activeLeft[lane] = signedByte(left ? selected[lane] : a[lane]);
            engine_input.weightAbove[lane] = signedByte(left ? b[lane] : selected[lane]);
        }
    }

    const auto output_signals = evaluateSaOutput(
        output_state,
        {previous_engine_output.storageReady, low_result_output.ready,
         low_result_output.ready_o, low_result_output.last,
         previous_engine_output.calcFinish, !keep_mode && (!expect_bias || bias_valid)});
    engine_input.outputStart = output_signals.start;
    output_state = output_signals.next;

    // The B-only tail drives EN_i_d in sa_feeder.sv but does not count
    // as another A/B pair for the programmed tile.
    const bool expect_b_tail = single_row_b && delayed_feeder_output.data_B_valid_o &&
                               delayed_feeder_output.data_A_valid_o &&
                               delayed_feeder_output.data_A_last_o;
    if (expect_b_tail &&
        (feeder_output.data_A_valid_o || !feeder_output.data_B_valid_o ||
         !feeder_output.data_B_last_o))
        throw std::logic_error("SA feeder: missing single-row B tail");
    if ((!expect_bias && feeder_output.data_C_valid_o) ||
        (!latched_transpose_mode && !expect_b_tail &&
         feeder_output.data_A_valid_o != feeder_output.data_B_valid_o))
        throw std::logic_error("SA feeder: unpaired A/B or unexpected bias token");
    if (feeder_output.data_C_valid_o) {
        if (bias_valid)
            throw std::logic_error("SA feeder: duplicate bias");
        for (unsigned lane = 0; lane < 32; ++lane) {
            unsigned packed_bias = unsigned(feeder_output.data_C_o[2 * lane]) |
                                   (unsigned(feeder_output.data_C_o[2 * lane + 1]) << 8);
            bias[lane] = packed_bias < 32768 ? int(packed_bias) : int(packed_bias) - 65536;
        }
        bias_valid = true;
    }

    TransposerInput t0_input{}, t1_input{};
    if (input_transpose) {
        // 参见 sa_feeder.sv 271-390 行。两个输入 bank 独立，仲裁使用沿前状态。
        TransposerInput bank0_input{}, bank1_input{};
        bank0_input.transpose = bank1_input.transpose = true;
        const bool load_b = rtl_transpose_b
            ? (delayed_feeder_output.input_switch_o & 2U) != 0 : transpose_b;
        bank0_input.row = bank1_input.row =
            load_b ? delayed_feeder_output.data_B_o : delayed_feeder_output.data_A_o;
        bank0_input.en = bank_signals.write0;
        bank1_input.en = bank_signals.write1;
        bank0_input.en_o = bank_signals.read0;
        bank1_input.en_o = bank_signals.read1;
        if (bank0_input.en || bank1_input.en)
            ++loaded_input_rows;
        bank_state = bank_signals.next;
        if (!wideMulti)
            input_transposers[0].clock(bank0_input);
        t0_input = bank0_input;
        t1_input = bank1_input;
    }
    if (wideMulti ? engine_input.enable
                  : (transpose_b
                         ? engine_input.enable
                         : (latched_transpose_mode == 1 ? feeder_output.data_B_valid_o
                                                        : (feeder_output.data_A_valid_o &&
                                                           feeder_output.data_B_valid_o)))) {
        const bool last_input_token = transpose_b ? delayed_feeder_output.data_A_last_o
                                      : wideMulti ? delayed_feeder_output.data_B_last_o
                                                  : feeder_output.data_B_last_o;
        if (input_pairs >= tokens_per_flow * flow_count *
                               (multi_matmul ? active_instruction_count : 1) ||
            (!latched_transpose_mode &&
             feeder_output.data_A_last_o !=
                 (input_pairs % tokens_per_flow == tokens_per_flow - 1)) ||
            last_input_token != (!single_row_b &&
                                 input_pairs % tokens_per_flow == tokens_per_flow - 1))
            throw std::logic_error("SA feeder: wrong compute token count/last");
        ++input_pairs;
    }
    // EN_i gates data_A, data_B and data_i_d together. The valid
    // and last bits still advance every cycle (sa_feeder.sv:108,139-149).
    auto next_feeder = feeder_output;
    if (!feeder_output.data_A_valid_o && !feeder_output.data_B_valid_o) {
        next_feeder.data_A_o = delayed_feeder_output.data_A_o;
        next_feeder.data_B_o = delayed_feeder_output.data_B_o;
        next_feeder.input_switch_o = delayed_feeder_output.input_switch_o;
    }
    delayed_feeder_output = next_feeder;

    // 输出转置器一次处理一帧，对应 RTL 的 OUT_FETCH_AHEAD=0。
    // 沿前寄存的 data/valid/last 在同一时钟沿送入最终输出寄存器。
    TransposerInput low_result_input{}, high_result_input{};
    low_result_input.transpose = result_transpose;
    low_result_input.en_o = output_signals.read;
    low_result_input.en = previous_engine_output.rowValid;
    high_result_input.transpose = result_transpose;
    high_result_input.en_o = wide_mode && output_signals.read && high_result_output.ready_o;
    high_result_input.en = wide_mode && previous_engine_output.rowValid;
    if (previous_engine_output.rowValid) {
        if (!low_result_output.ready || received_result_rows >= 32 ||
            previous_engine_output.rowIndex != received_result_rows ||
            previous_engine_output.calcFinish != (received_result_rows == 31))
            throw std::logic_error("SA feeder: unexpected engine row sequence");
        for (unsigned column = 0; column < 32; ++column) {
            const uint16_t quantized_result =
                static_cast<uint16_t>(previous_engine_output.scoreRow[column]);
            low_result_input.row[column] = static_cast<uint8_t>(quantized_result);
            high_result_input.row[column] = static_cast<uint8_t>(quantized_result >> 8);
        }
        ++received_result_rows;
        if (multi_matmul && received_result_rows == 32)
            received_result_rows = 0;
    }

    const bool previous_last = output.valid && output.last;
    output.result = output_signals.resultValidGate ? low_result_output.data : RfBlock{};
    // In the RTL's direct ABD path T1 receives no input and is never
    // routed a high result row (sa_feeder.sv steer_logic, trans1_rden).
    // The candidate backend retains the proposed high-byte routing.
    const bool direct_rtl_wide = wide_mode && !candidate_routing &&
        !latched_transpose_mode && !convolution && !pointwise && !latched_reuse_mode;
    if (wide_mode) {
        if (high_result_output.valid != low_result_output.valid ||
            high_result_output.last != low_result_output.last)
            throw std::logic_error("SA feeder: wide transposer mismatch");
        for (unsigned column = 0; column < 32; ++column) {
            output.wide_result[2 * column] = low_result_output.data[column];
            output.wide_result[2 * column + 1] = direct_rtl_wide
                ? t1_output.data[column] : high_result_output.data[column];
        }
    }
    output.valid = output_signals.resultValidGate && low_result_output.valid;
    output.last = output_signals.resultLast;
    output.update_finished = keep_mode ? previous_engine_output.peFinish : previous_last;

    if (wideMulti && latched_reuse_mode != 2) {
        // 实验性重叠执行按资源可用情况决定何时启动。
        // 提前启动使用一帧已完整预取的数据。暂缓后续 RF/DDR 突发请求，
        // 等高字节输出 bank 释放后再补充输入。
        if (previous_engine_output.peFinish)
            ++peFinishedFrames;
        if (refillHold && consumeTokens >= firstComputeTarget &&
            loadTokens >= refillTarget && completed_output_frames >= priorOutputTarget)
            refillHold = false;
        output.update_finished = false;
        // 指令间预取延迟时，可能在 peFinish 之后才完成。
        // 保存已收到的完成信号，直到输入帧完整就绪。
        if (issuedUpdates + 1 < active_instruction_count &&
            peFinishedFrames > issuedUpdates && completed_output_frames >= issuedUpdates &&
            !refillHold && loadTokens == consumeTokens + 32) {
            if (loadTokens != consumeTokens + 32 ||
                consumeTokens != 32U * flow_count * (issuedUpdates + 1))
                throw std::logic_error(
                    "overlap admission requires one complete prefetched frame");
            ++issuedUpdates;
            output.update_finished = true;
            refillHold = true;
            firstComputeTarget = consumeTokens + 32;
            refillTarget =
                std::min(32U * flow_count * active_instruction_count, loadTokens + 32);
            priorOutputTarget = issuedUpdates;
        }
        else if (issuedUpdates + 1 == active_instruction_count && previous_last &&
                 completed_output_frames + 1 == active_instruction_count) {
            ++issuedUpdates;
            output.update_finished = true;
            refillHold = false;
        }
    }
    else if (multi_matmul || (convolution && active_instruction_count > 1)) {
        // 对照 sa_feeder.sv 的 FIRSTOUT/PINGPONG/LASTPINGPONG，使用沿前标志值。
        const bool current_ins_out = last_ins_d && !keep_mode;
        const auto update_signals = evaluateSaUpdate(
            update_state, current_ins_out, keep_mode, convolution && !keep_mode,
            previous_engine_output.peFinish, previous_last);
        output.update_finished = update_signals.finished;
        update_state = update_signals.next;
    }

    last_ins_d = last_instruction_flag;
    result_transposer.clock(low_result_input);
    if (wideMulti) {
        if (previous_engine_output.rowValid && highBank < 0) {
            // 沿用原有 T1/T2 的结果拼接结构，高字节输出固定由 T1 提供。
            // T0 只用于输入。
            if (frameTag[1] >= 0 || !input_transposers[1].evaluate().ready)
                throw std::logic_error("wide multi: T1 not free for high output");
            highBank = 1;
            input_transposers[highBank].reset();
        }
        const int high_output_bank = highBank;
        if (high_output_bank >= 0 &&
            ((high_output_bank == 0 && (bank_signals.write0 || bank_signals.read0)) ||
             (high_output_bank == 1 && (bank_signals.write1 || bank_signals.read1))))
            throw std::logic_error("wide multi: shared bank conflict");
        high_result_input.disable_fetch_ahead = true;
        // 每个物理 bank 在同一模拟时钟沿只更新一次。
        input_transposers[0].clock(high_output_bank == 0 ? high_result_input : t0_input);
        input_transposers[1].clock(high_output_bank == 1 ? high_result_input : t1_input);
        if (input_transposers[0].evaluate().error ||
            input_transposers[1].evaluate().error || result_transposer.evaluate().error)
            throw std::logic_error("wide multi: transposer overflow");
        if (previous_last && high_output_bank >= 0) {
            input_transposers[high_output_bank].reset();
            highBank = -1;
        }
    }
    else if (share_high) {
        // 针对 RTL 中 T1 高字节输出路由缺失的候选修正。
        // 带转置的单指令模式在输出结果帧前释放输入 bank。
        // 不带输入转置的 ABDT 多指令模式无须占用输入转置器，
        // 因此 T1 输出可与下一帧 PE 计算重叠。
        if (previous_engine_output.rowValid && !t1_output_owned) {
            if ((input_transpose &&
                 (active_instruction_count != 1 ||
                  input_pairs != tokens_per_flow * flow_count || engine_input.enable)) ||
                (!input_transpose && !multi_matmul &&
                 (input_pairs != tokens_per_flow * flow_count || engine_input.enable)) ||
                t1_input.en || t1_input.en_o)
                throw std::logic_error(
                    "shared T1 still has live input work at high-output reservation");
            // 某个输入 bank 可能存有尚未使用的预取帧。
            // 该单指令命令已无后续输入，因此在复用 T1 前显式清除该帧。
            // 这是对硬件清理行为的修正提议。
            // 原 RTL 是否执行这一步清除尚未确认。
            input_transposers[1].reset();
            t1_output_owned = true;
        }
        if (t1_output_owned) {
            if (t1_input.en || t1_input.en_o)
                throw std::logic_error("shared T1 conflicting input/output requests");
            high_result_input.disable_fetch_ahead = true;
            input_transposers[1].clock(high_result_input);
            if (previous_last)
                t1_output_owned = false;
        }
        else if (input_transpose)
            input_transposers[1].clock(t1_input);
    }
    else {
        if (input_transpose)
            input_transposers[1].clock(t1_input);
        result_high_transposer.clock(high_result_input);
    }

    engine.clock(engine_input);

    if (previous_last || (keep_mode && previous_engine_output.peFinish)) {
        ++completed_output_frames;
        if (completed_output_frames == active_instruction_count) {
            if (wideMulti) {
                if ((latched_reuse_mode != 2 &&
                     (peFinishedFrames != active_instruction_count ||
                      issuedUpdates != active_instruction_count || refillHold ||
                      loadTokens != consumeTokens)) ||
                    consumeTokens != 32U * flow_count * active_instruction_count ||
                    input_pairs != consumeTokens || highBank >= 0 ||
                    loadTokens < consumeTokens || loadTokens - consumeTokens > 32 ||
                    loadTokens % 32 != 0)
                    throw std::logic_error("wide multi: incomplete final frame");
                // A 复用可能额外预取一帧完整的输入。
                // 仅在最后一帧输出后清除这份多余数据，保留仍待执行的指令数据。
                unsigned remaining_prefetched_frames = 0;
                for (int bank_index = 0; bank_index < 2; ++bank_index) {
                    if (frameTag[bank_index] >= 0) {
                        if (frameTag[bank_index] != int(consumeTokens / 32) ||
                            !input_transposers[bank_index].evaluate().ready_o)
                            throw std::logic_error(
                                "wide multi: incomplete speculative frame");
                        ++remaining_prefetched_frames;
                    }
                    input_transposers[bank_index].reset();
                }
                if (remaining_prefetched_frames * 32U != loadTokens - consumeTokens)
                    throw std::logic_error(
                        "wide multi: prefetched frame accounting mismatch");
                frameTag = {{-1, -1}};
                loadBank = -1;
            }
            active = false;
            retained = keep_mode;
        }
        else if (!multi_matmul) {
            // 卷积 RTL 会等当前输出完成后才接收下一条指令。
            // 新帧使用重新初始化的 PE 累加器和输出计数器。
            if (feeder_output.data_A_valid_o || feeder_output.data_B_valid_o ||
                feeder_output.data_C_valid_o)
                throw std::logic_error("SA feeder: overlapping serialized conv frames");
            engine.reset();
            TransposerInput clear{};
            clear.clear = true;
            result_transposer.clock(clear);
            result_high_transposer.clock(clear);
            delayed_feeder_output = {};
            input_pairs = received_result_rows = 0;
            bias = {};
            bias_valid = false;
            output_state = {};
            shift_ctl = false;
            previous_compute_enable = false;
        }
    }
}

}
}
