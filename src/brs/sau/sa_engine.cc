#include "brs/sau/sa_engine.hh"

#include <algorithm>

namespace gem5
{
namespace brs
{

namespace
{

int16_t quantize(int32_t accumulator, int16_t bias, uint8_t cutbit, bool wide_result)
{
    const int32_t biased = std::clamp(accumulator + bias, -(1 << 23), (1 << 23) - 1);
    const int64_t divisor = int64_t{1} << (cutbit & 0x1fu);
    const int64_t shifted =
        biased >= 0 ? biased / divisor : -((-int64_t{biased} + divisor - 1) / divisor);

    const int64_t min_result = wide_result ? -32768 : -128;
    const int64_t max_result = wide_result ? 32767 : 127;

    return static_cast<int16_t>(std::clamp(shifted, min_result, max_result));
}

} // anonymous namespace

void SaEngine::reset()
{
    for (auto &row : rows) {
        row.reset();
    }
    controlDelay = {};
    finishDelay = {};
    maskDelay = {};
    calcCount = 0;
    singleColumn = 1;
    rowCount = 0;
    internalFinish = false;
    enableD1 = false;
    outputToken = false;
    output.storageReady = false;
}

SaEngineOutput SaEngine::evaluate() const
{
    auto result = output;
    result.peFinish = rows.front().evaluate().peValid;

    return result;
}

void SaEngine::clock(const SaEngineInput &input)
{
    if (!input.resetN) {
        reset();
    }

    std::array<SaRowOutput, MacroRows> previous_row_outputs{};
    const SaRowOutput *streaming_row_output = nullptr;
    for (std::size_t row_index = 0; row_index < rows.size(); ++row_index) {
        previous_row_outputs[row_index] = rows[row_index].evaluate();
        if (previous_row_outputs[row_index].streamValid) {
            streaming_row_output = &previous_row_outputs[row_index];
        }
    }

    // 这些输出在时钟沿寄存，复位有效期间也会更新。
    output.rowValid = streaming_row_output != nullptr;
    output.rowIndex = rowCount;
    output.calcFinish = output.rowValid && rowCount == 31;
    const bool useBias =
        output.rowValid && ((input.calcMode & 0x3u) == 0b01 || input.pointwiseBias);
    for (std::size_t column_index = 0; column_index < SaRowColumns; ++column_index) {
        const int32_t accumulator =
            streaming_row_output ? streaming_row_output->scoreRow[column_index] : 0;
        const int16_t bias = useBias ? input.biasAbove[column_index] : 0;
        output.scoreRow[column_index] =
            quantize(accumulator, bias, input.cutbit, input.shiftMode);
    }

    const RowControl input_control{
        static_cast<uint8_t>((input.shiftMode ? 2u : 0u) | (input.shiftCtl ? 1u : 0u)),
        (input.flowMode & 0b10u) != 0, input.enable};

    const uint32_t rawMask =
        (input.registerMode & 0x3u) == 0b10 ? singleColumn : ~uint32_t{0};
    uint32_t topMask = rawMask & 0xFu;
    auto topWeight = input.weightAbove;
    for (std::size_t column_group = 1; column_group < MacroCols; ++column_group) {
        const std::size_t first_column = column_group * GroupSize;
        std::copy_n(weightDelay[column_group - 1].data() + first_column, GroupSize,
                    topWeight.data() + first_column);
        topMask |= maskDelay[column_group - 1] & (0xFu << first_column);
    }

    bool anyEnable = false;
    for (std::size_t row_index = 0; row_index < rows.size(); ++row_index) {
        const auto &control = row_index == 0 ? input_control : controlDelay[row_index - 1];
        const auto &activation =
            row_index == 0 ? input.activeLeft : activeDelay[row_index - 1];
        const std::size_t activation_offset = (MacroRows - 1 - row_index) * GroupSize;

        SaRowInput row_input;
        std::copy_n(activation.data() + activation_offset, GroupSize,
                    row_input.activeLeft.data());
        row_input.weightAbove =
            row_index == 0 ? topWeight : previous_row_outputs[row_index - 1].weightBelow;
        row_input.peWstrb =
            row_index == 0 ? topMask : previous_row_outputs[row_index - 1].peWstrbBelow;
        row_input.token =
            row_index == 0 ? outputToken : previous_row_outputs[row_index - 1].token;
        row_input.enable = control.enable;
        row_input.shiftMode = control.shiftMode;
        row_input.keepMode = control.keepMode;
        row_input.accFinish = finishDelay[row_index];
        row_input.resetN = input.resetN;
        rows[row_index].clock(row_input);
        anyEnable |= row_input.enable;
    }

    // RTL 中的激活值和权重数据寄存器均无复位逻辑。
    if (anyEnable) {
        std::move_backward(activeDelay.begin(), activeDelay.end() - 1, activeDelay.end());
        std::move_backward(weightDelay.begin(), weightDelay.end() - 1, weightDelay.end());
        activeDelay.front() = input.activeLeft;
        weightDelay.front() = input.weightAbove;
    }

    if (!input.resetN) {
        return;
    }

    if (anyEnable) {
        std::move_backward(maskDelay.begin(), maskDelay.end() - 1, maskDelay.end());
        maskDelay.front() = rawMask;
    }
    std::move_backward(controlDelay.begin(), controlDelay.end() - 1, controlDelay.end());
    controlDelay.front() = input_control;
    std::move_backward(finishDelay.begin(), finishDelay.end() - 1, finishDelay.end());
    finishDelay.front() = internalFinish;

    const int target_cycles = input.calcCycles & 0x7ffu;
    internalFinish = input.enable && target_cycles > 0 && calcCount == target_cycles - 1;
    if (internalFinish) {
        calcCount = 0;
    }
    else if (input.enable) {
        calcCount = (calcCount + 1u) & 0x7ffu;
    }

    const bool setStorageReady = previous_row_outputs[0].osValid && !input_control.keepMode;
    if (setStorageReady) {
        singleColumn = 1;
    }
    else if (enableD1 && !input.enable && input.shiftMode == input.shiftCtl) {
        singleColumn = (singleColumn << 1) | (singleColumn >> 31);
    }
    enableD1 = input.enable;

    if (output.calcFinish) {
        output.storageReady = false;
    }
    else if (setStorageReady) {
        output.storageReady = true;
    }

    if (input.outputStart) {
        outputToken = true;
    }
    else if (output.calcFinish) {
        outputToken = false;
    }

    if (output.rowValid && input.outputReady) {
        rowCount = (rowCount + 1u) & 0x1fu;
    }
}

} // namespace brs
} // namespace gem5
