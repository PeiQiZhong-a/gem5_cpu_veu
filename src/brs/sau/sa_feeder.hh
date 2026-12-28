#ifndef __BRS_SAU_SA_FEEDER_HH__
#define __BRS_SAU_SA_FEEDER_HH__

#include "brs/sau/feeder.hh"
#include "brs/sau/sa_engine.hh"
#include "brs/sau/transposer_tiny.hh"
#include "brs/sau/sa_feeder_control.hh"

namespace gem5
{
namespace brs
{

struct SaFeederOutput
{
    RfBlock result{};
    std::array<uint8_t, 64> wide_result{};
    bool valid = false, last = false, execute_finished = false, update_finished = false;
};

// 只读诊断接口，读取时不会更新状态或影响时序。
struct SaFeederResourceState
{
    bool tracked = false, active = false;
    int highBank = -1;
    std::array<int, 2> frameTag{{-1, -1}};
    unsigned loaded = 0, consumed = 0, completed = 0;
    bool separateHighIdle = true;
    bool refillHold = false;
    unsigned refillTarget = 0, firstComputeTarget = 0, priorOutputTarget = 0;
    bool ready0 = true, ready1 = true;
};

// 管理输入转置 bank，向 PE 阵列逐拍供数并组织计算结果。
// 命令组合的支持范围由 TimingSau 检查。
class SaFeeder
{
  public:
    void reset();
    void clock(const FeederOutput &feeder_output,
               bool start_command,
               uint8_t cutbit,
               bool transpose_output,
               unsigned flows_per_instruction = 1,
               unsigned kernel_size = 0,
               bool has_bias = false,
               bool retain_accumulators = false,
               unsigned register_mode = 0,
               unsigned input_transpose_mode = 0,
               unsigned instruction_count = 1,
               unsigned reuse_mode = 0,
               bool wide_mode_enabled = false,
               bool last_instruction_flag = false,
               bool candidate_routing = false,
               bool resource_refill = false,
               bool single_row_b = false);

    SaFeederOutput evaluate() const
    {
        // sa_feeder.sv wires pe_finish_o directly to execute_done_flag_o.
        auto signals = output;
        signals.execute_finished = engine.evaluate().peFinish;
        return signals;
    }

    SaEngineOutput engineOutput() const { return engine.evaluate(); }

    unsigned inputCount() const { return input_pairs; }

    SaFeederResourceState resourceState() const
    {
        const auto high_result_output = result_high_transposer.evaluate();
        return {wideMulti,
                active,
                highBank,
                frameTag,
                loadTokens,
                consumeTokens,
                completed_output_frames,
                high_result_output.ready && !high_result_output.ready_o &&
                    !high_result_output.valid,
                refillHold,
                refillTarget,
                firstComputeTarget,
                priorOutputTarget,
                input_transposers[0].evaluate().ready,
                input_transposers[1].evaluate().ready};
    }

    bool hasRetained() const { return retained; }

    bool canContinue(unsigned kernel_size,
                     unsigned register_mode,
                     unsigned input_transpose_mode,
                     bool wide_mode_enabled = false) const
    {
        return retained_kernel == kernel_size && latched_register_mode == register_mode &&
               latched_transpose_mode == input_transpose_mode &&
               wide_mode == wide_mode_enabled;
    }

  private:
    SaEngine engine{};
    std::array<TransposerTiny, 2> input_transposers{TransposerTiny{true},
                                                    TransposerTiny{true}};
    SaInputBankState bank_state{};
    unsigned latched_reuse_mode = 0, latched_transpose_mode = 0, loaded_input_rows = 0,
             active_instruction_count = 1, completed_output_frames = 0;
    FeederOutput delayed_feeder_output{};
    TransposerTiny result_transposer{false};
    TransposerTiny result_high_transposer{false};
    bool share_high = false, t1_output_owned = false;
    // 实验性的宽位多指令模式为两个物理输入 bank 显式跟踪帧归属。
    // 暂停计算时，高字节输出借用空闲 bank。
    bool wideMulti = false;
    int highBank = -1;
    std::array<int, 2> frameTag{{-1, -1}};
    unsigned loadTokens = 0, consumeTokens = 0;
    int loadBank = -1;
    bool refillHold = false;
    unsigned refillTarget = 0, firstComputeTarget = 0, priorOutputTarget = 0;
    unsigned peFinishedFrames = 0, issuedUpdates = 0;
    bool wide_mode = false, shift_ctl = false, previous_compute_enable = false;
    SaUpdateState update_state = SaUpdateState::First;
    bool last_ins_d = false;
    SaFeederOutput output{};
    unsigned input_pairs = 0, received_result_rows = 0, flow_count = 1,
             tokens_per_flow = 32, retained_kernel = 0, latched_register_mode = 0;
    bool convolution = false, pointwise = false, expect_bias = false, bias_valid = false,
         keep_mode = false, retained = false;
    std::array<int16_t, 32> bias{};
    SaOutputState output_state{};
    bool active = false, result_transpose = false;
    uint8_t result_cutbit = 0;
};

}
}

#endif
