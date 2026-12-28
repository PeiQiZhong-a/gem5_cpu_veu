#include "brs/sau/shift_register.hh"

#include <algorithm>

namespace gem5
{
namespace brs
{

void ShiftRegister::reset()
{
    // RTL 中的 FFNR 寄存器 shift_data 没有复位逻辑，仅在模型构造时初始化。
    stride_data = {};
    shift_count = 0;
    active = tail_pending = tail_clear = false;
    output_valid = output_last = output_almost_last = false;
}

ShiftRegister::StrideBuffer
ShiftRegister::strideBuffer(const ShiftRegisterInput &input) const
{
    auto buffer = stride_data;
    if (input.stride_flag && shift_count == 1) {
        std::copy(shift_data.begin(), shift_data.end(), buffer.begin());
        std::copy(input.data_i.begin(), input.data_i.end(), buffer.begin() + 32);
    }

    return buffer;
}

ShiftRegisterOutput ShiftRegister::evaluate(const ShiftRegisterInput &input) const
{
    ShiftRegisterOutput output{shift_data, output_valid, output_last, output_almost_last};
    if (input.stride_flag) {
        auto buffer = strideBuffer(input);
        for (unsigned byte_index = 0; byte_index < 32; ++byte_index)
            output.data_o[byte_index] = buffer[2 * byte_index];
    }

    return output;
}

void ShiftRegister::clock(const ShiftRegisterInput &input)
{
    // 参见 shift_register.sv 57-86、98-141 行。所有值均由沿前状态计算。
    const unsigned kernel_size = input.conv_kernal_i & 7U;
    const bool bypass_shift_sequence = kernel_size <= 1;
    const bool shift_finished =
        bypass_shift_sequence ? input.EN_i : shift_count == ((kernel_size - 1U) & 7U);
    const bool shift_enabled = active || input.EN_i;
    RfBlock next_shift_data{};
    if (shift_enabled) {
        if (shift_count == 0)
            next_shift_data = input.data_i;
        else {
            std::copy(shift_data.begin() + 1, shift_data.end(), next_shift_data.begin());
            const unsigned source_byte_number =
                kernel_size >= 3 || input.data_x_continue_i ? shift_count
                                                           : 30U + shift_count;
            next_shift_data[31] =
                source_byte_number == 0 || source_byte_number > 32
                    ? 0
                    : input.data_i[source_byte_number - 1];
        }
    }

    auto buffer = strideBuffer(input);
    StrideBuffer next_stride_data{};
    if (input.stride_flag && shift_count >= 2) {
        std::copy(buffer.begin() + 1, buffer.end() - 1, next_stride_data.begin());
        if (kernel_size >= 3) {
            if (shift_count <= 6) {
                next_stride_data[62] = input.data_i[shift_count - 2];
                next_stride_data[63] = input.data_i[shift_count - 1];
            }
        }
        else {
            next_stride_data[62] = input.data_i[30];
            next_stride_data[63] = input.data_i[31];
        }
    }
    else
        std::copy(buffer.begin() + 1, buffer.end(), next_stride_data.begin());

    const bool tail_done =
        input.stride_flag && (tail_pending || input.data_last_i) && shift_finished;
    stride_data = tail_clear ? StrideBuffer{} : next_stride_data;
    tail_clear = tail_done;
    if (tail_done)
        tail_pending = false;
    else if (input.data_last_i && input.stride_flag)
        tail_pending = true;

    output_almost_last = !bypass_shift_sequence && shift_count == ((kernel_size - 2U) & 7U);
    output_last = shift_finished;
    output_valid = shift_enabled;
    shift_data = next_shift_data;

    if (shift_finished) {
        active = false;
        shift_count = 0;
    }
    else {
        if (input.EN_i)
            active = true;
        if (shift_enabled)
            shift_count = (shift_count + 1U) & 7U;
    }
}

}
}
