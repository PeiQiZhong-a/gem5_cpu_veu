#include "brs/sau/register_file_in.hh"

namespace gem5
{
namespace brs
{

using CoreState = registerfile_state_e;

void RegisterFileIn::reset()
{
    current = RegisterFileInState{};
    // sram_reg.sv 中的 mem 和 rdata_q 均无复位逻辑。
}

bool RegisterFileIn::writeValid() const
{
    return current.padding_shifted_valid &&
           (!current.compact_after_shifter || !current.first_after_shifter);
}

uint8_t RegisterFileIn::writePtr() const
{
    return current.compact_after_shifter ? current.compact_ptr_after_shifter
                                         : current.pipe[PAD_DELAY - 1].data_ptr;
}

RegisterFileInOutput RegisterFileIn::evaluate() const
{
    RegisterFileInOutput output{};
    output.data_o = current.pw_zero_d ? RfBlock{} : sram_rdata;
    output.data_valid_o = current.data_valid_o;
    output.data_last_o = current.data_last_o;
    output.data_x_continue_o = current.data_x_continue_o;
    output.compact_rf_load_done_o =
        current.compact_after_shifter && writeValid() && current.token_last_after_shifter;

    return output;
}

RfBlock RegisterFileIn::shiftBlock(const RfBlock &input_data,
                                   const RfBlock &previous_data,
                                   unsigned padding_bytes,
                                   bool first_block)
{
    RfBlock shifted_data{};
    for (unsigned byte_index = 0; byte_index < shifted_data.size(); ++byte_index) {
        if (byte_index < padding_bytes) {
            shifted_data[byte_index] =
                first_block
                    ? 0
                    : previous_data[shifted_data.size() - padding_bytes + byte_index];
        }
        else {
            shifted_data[byte_index] = input_data[byte_index - padding_bytes];
        }
    }

    return shifted_data;
}

// 组合读控制，对应 RTL 93、118-122、261-301、360-368 行。
RegisterFileIn::ReadControl RegisterFileIn::calcRead(const RegisterFileInInput &input) const
{
    ReadControl read_control{};
    const auto core_state = current.pipe[PAD_DELAY - 2].core_state;
    const bool start_read =
        input.force_refill ||
        (input.data_rden_i &&
         (input.EN_i || core_state == CoreState::TRANSPOSE_LOAD ||
          (core_state == CoreState::REUSE_LOAD && (input.reuse_mode_i & 3U) == 2U)));
    read_control.active = (current.state == ReadState::IDLE && start_read) ||
                          current.state == ReadState::BURST;

    // RTL 的计数器和上限均为 6 位，burst 为 0 时上限回绕为 63。
    read_control.end_x = current.cnt_x == ((unsigned(input.internal_x_burst_i) - 1U) & 63U);
    read_control.end_y = current.cnt_y == ((unsigned(input.internal_y_burst_i) - 1U) & 63U);
    read_control.end_flow =
        current.cnt_flow == ((unsigned(input.internal_flow_burst_i) - 1U) & 63U);
    read_control.end_ins =
        current.cnt_ins == ((unsigned(input.internal_ins_burst_i) - 1U) & 63U);
    read_control.concat = (input.conv_kernal_i & 6U) != 0;

    uint8_t base_address = 0, address_step = 0;
    if (!read_control.end_y) {
        base_address = current.addr_y_base;
        address_step = input.internal_y_step_i;
    }
    else if (!read_control.end_flow) {
        base_address = current.addr_flow_base;
        address_step = input.internal_flow_step_i;
    }
    else if (!read_control.end_ins) {
        base_address = current.addr_ins_base;
        address_step = input.internal_ins_step_i;
    }
    read_control.next_base_addr =
        static_cast<uint8_t>(unsigned(base_address) + address_step);

    read_control.pw_zero = input.pw_mode_i && current.cnt_y >= input.pw_channels_i;
    if (input.pw_mode_i) {
        const unsigned pointwise_index =
            (unsigned(current.cnt_y) * (input.pw_width_blocks_i & 511U) +
             input.pw_spatial_block_i) &
            0x3FFFU;
        read_control.rd_ptr_wide = read_control.pw_zero ? 0 : (pointwise_index & 511U);
    }
    else {
        read_control.rd_ptr_wide =
            unsigned(current.addr_current) + (input.internal_ins_base_i & 63U);
    }
    read_control.rd_ptr = static_cast<uint8_t>(read_control.rd_ptr_wide);

    return read_control;
}

// 时序读状态机和输出控制，对应 RTL 303-374 行。
void RegisterFileIn::advanceRead(const ReadControl &read_control,
                                 const RegisterFileInInput &input,
                                 RegisterFileInState &next) const
{
    next.all_done_o = false;
    if (read_control.active) {
        if (!read_control.end_x) {
            next.state = ReadState::BURST;
            next.cnt_x = (current.cnt_x + 1U) & 63U;
            next.addr_current = static_cast<uint8_t>(
                unsigned(current.addr_current) + input.internal_x_step_i);
        }
        else if (!read_control.end_y) {
            next.state = read_control.concat ? ReadState::IDLE : ReadState::BURST;
            next.cnt_x = 0;
            next.cnt_y = (current.cnt_y + 1U) & 63U;
            next.addr_current = next.addr_y_base = read_control.next_base_addr;
        }
        else {
            next.state = ReadState::IDLE;
            next.cnt_x = next.cnt_y = 0;
            next.addr_current = read_control.next_base_addr;
            if (!read_control.end_flow) {
                next.cnt_flow = (current.cnt_flow + 1U) & 63U;
                next.addr_y_base = next.addr_flow_base = read_control.next_base_addr;
            }
            else if (!read_control.end_ins) {
                next.cnt_flow = 0;
                next.cnt_ins = (current.cnt_ins + 1U) & 63U;
                next.addr_y_base = next.addr_flow_base = next.addr_ins_base =
                    read_control.next_base_addr;
            }
            else {
                next.all_done_o = true;
                next.cnt_flow = next.cnt_ins = 0;
                next.addr_y_base = next.addr_flow_base = next.addr_ins_base = 0;
            }
        }
    }

    // Last 无需由 active 门控，数据也无需由 register_out_valid 门控。
    next.pw_zero_d = read_control.pw_zero;
    next.register_out_valid =
        read_control.active && current.register_avail_label[read_control.rd_ptr];
    next.data_valid_o = read_control.active;
    next.data_last_o = read_control.end_x && read_control.end_y;
    if (read_control.active) {
        next.data_x_continue_o = current.cnt_x != 0;
    }
    next.read_ptr_out_of_range =
        read_control.active && read_control.rd_ptr_wide >= REGDEPTH;
}

void RegisterFileIn::clock(const RegisterFileInInput &input)
{
    RegisterFileInState next = current;

    // 1. 读取沿前的控制流水级，对应 RTL 下标 6 和 7。
    const auto &stage6 = current.pipe[PAD_DELAY - 2];
    const auto &stage7 = current.pipe[PAD_DELAY - 1];
    const bool shift_input_valid =
        input.EN_i && stage6.core_state == CoreState::REGISTER_LOAD;
    const bool rf_write_valid = writeValid();
    const uint8_t rf_write_ptr = writePtr();
    const auto read_control = calcRead(input);

    // 2. 移位控制流水线，见 register_file_in.sv 94-116 行。
    next.pipe[0] = {
        input.core_state_i, input.pad_flag_i, input.data_i_ptr,
        input.register_clear_flag_i};
    for (unsigned stage = 1; stage < PAD_DELAY; ++stage) {
        next.pipe[stage] = current.pipe[stage - 1];
    }

    // 3. 填充移位器，见 register_file_in.sv 141-176 行。
    const bool zero_input = input.data_compact_i ? input.data_zero_i : stage6.pad_flag;
    const RfBlock padding_input = zero_input ? RfBlock{} : input.data_i;
    const unsigned padding_bytes =
        input.data_compact_i ? ((32U - (input.window_byte_offset_i & 31U)) & 15U)
                             : (input.pad_i & 15U);
    const bool first_block =
        input.data_compact_i ? input.data_first_i
                             : (stage6.data_ptr == 0 || stage7.pad_flag);
    if (shift_input_valid) {
        next.padding_shifted_data =
            shiftBlock(padding_input, current.prev_data_q, padding_bytes, first_block);
        next.prev_data_q = padding_input;
    }
    next.padding_shifted_valid = shift_input_valid;
    next.compact_after_shifter = input.data_compact_i;
    next.first_after_shifter = input.data_first_i;
    next.token_last_after_shifter = input.data_token_last_i;
    next.compact_ptr_after_shifter = input.data_compact_ptr_i;

    // 4. 可用性标志。RTL 中无需由 core_state_d 门控。
    if (stage7.clear) {
        next.register_avail_label.reset();
    }
    else if (rf_write_valid) {
        next.register_avail_label.set(rf_write_ptr);
    }

    // 5. 单端口 SRAM 根据沿前的第 7 级状态选择读或写。
    if (stage7.core_state == CoreState::REGISTER_LOAD) {
        if (rf_write_valid) {
            sram_rdata = storage[rf_write_ptr]; // 读取旧数据，与 sram_reg.sv 一致。
            storage[rf_write_ptr] = current.padding_shifted_data;
        }
    }
    else if (read_control.active && !read_control.pw_zero) {
        sram_rdata = storage[read_control.rd_ptr];
    }

    // 6. 读状态机和输出寄存器采样同一份沿前状态。
    advanceRead(read_control, input, next);

    current = next;
}

} // namespace brs
} // namespace gem5
