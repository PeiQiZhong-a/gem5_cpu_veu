#include "brs/sau/register_addr.hh"

#include <stdexcept>

namespace gem5
{
namespace brs
{

void RegisterAddr::reset()
{
    current = RegisterAddrState{};
}

RegisterAddrOutput RegisterAddr::evaluate() const
{
    return current.output;
}

void RegisterAddr::clock(const RegisterAddrInput &input)
{
    RegisterAddrState next = current;

    // 参见 register_addr.sv 95-120、247-290 行。当前的填充和 Compact 配置
    // 与沿前状态及地址计数器一起采样。
    const bool running = current.state == state_e::RUNNING;
    const bool pad = (input.pad_i & 15U) != 0;
    const bool y_pad =
        pad && (current.current_y < (input.reg_valid_y_start_i & 63U) ||
                current.current_y > (input.reg_valid_y_end_i & 63U));
    const bool x_pad =
        pad && (current.current_x < (input.reg_valid_x_start_i & 63U) ||
                current.current_x > (input.reg_valid_x_end_i & 63U));
    const int virtual_block = int(input.reg_valid_x_start_i & 63U) - 1 + int(current.cnt_x);
    const bool compact_zero = virtual_block < 0 ||
                              virtual_block > int(input.reg_valid_x_end_i & 63U) ||
                              current.cnt_y < (input.reg_valid_y_start_i & 63U) ||
                              current.cnt_y > (input.reg_valid_y_end_i & 63U);
    const bool compact = input.compact_mode_i && running;

    auto &address_output = next.output;
    address_output.load_done_flag = false;
    address_output.register_rdaddr_o =
        compact && !compact_zero ? current.row_start_addr + US * unsigned(virtual_block)
                                 : current.current_addr;
    address_output.register_compact_wrptr_o = uint8_t(current.compact_write_count);
    address_output.register_wrptr_o =
        input.compact_mode_i ? address_output.register_compact_wrptr_o : current.cnt;
    address_output.register_token_valid_o = running;
    address_output.register_compact_mode_o = compact;
    address_output.register_zero_flag_o = compact && compact_zero;
    address_output.register_first_token_o = compact && current.cnt_x == 0;
    address_output.register_rdaddr_valid_o = running && !(compact && compact_zero);
    address_output.register_rdaddr_last_o =
        running && current.cnt_x == current.burst_limit &&
        current.cnt_y == current.y_limit && current.cnt_c == current.c_limit;
    address_output.register_token_last_o = address_output.register_rdaddr_last_o;
    address_output.register_padding_flag_o =
        input.compact_mode_i ? compact_zero : (x_pad || y_pad);

    // 2. IDLE：锁存配置和初始地址
    if (current.state == state_e::IDLE) {
        if (input.load_ins_valid_i) {
            // 默认 RTL 位宽为 X/Y 各 6 位，通道 8 位。
            if (input.register_x_burst_i > (input.pw_mode_i ? 256U : 63U) ||
                input.register_y_cycle_i > 63) {
                throw std::invalid_argument(
                    "RegisterAddr: unsupported burst/cycle configuration");
            }
            next.burst_limit =
                (input.register_x_burst_i - 1U) & (input.pw_mode_i ? 511U : 63U);
            next.y_limit = (input.register_y_cycle_i - 1U) & 63U;
            next.c_limit = input.register_c_cycle_i - 1U;
            next.step_y_bytes = uint32_t(input.register_y_step_i) * US;
            next.step_c_bytes =
                input.pw_mode_i ? input.pw_plane_bytes_i
                                : uint32_t(input.register_c_step_i) * next.step_y_bytes;

            next.cnt_x = 0;
            next.cnt_y = 0;
            next.cnt_c = 0;
            next.current_x = next.current_y = 0;
            next.compact_write_count = 0;
            next.cnt = 0;
            next.current_addr = input.register_base_addr_i;
            next.row_start_addr = input.register_base_addr_i;
            next.channel_start_addr = input.register_base_addr_i;
            if (input.register_x_burst_i && input.register_y_cycle_i &&
                input.register_c_cycle_i) {
                next.state = state_e::RUNNING;
            }
            else {
                next.output.load_done_flag = true;
            }
        }
    }

    // 3. RUNNING：每个时钟沿处理一个逻辑位置
    else if (current.state == state_e::RUNNING) {
        next.cnt = static_cast<uint8_t>(current.cnt + 1U);
        if (input.compact_mode_i && current.cnt_x != 0) {
            if (current.compact_write_count >= 256)
                throw std::out_of_range("RegisterAddr: compact RF pointer overflow");
            next.compact_write_count = (current.compact_write_count + 1U) & 511U;
        }

        // 同一行继续读取
        if (current.cnt_x < current.burst_limit) {
            next.cnt_x = current.cnt_x + 1U;
            next.current_x = (current.current_x + 1U) & 63U;
            if (!x_pad && !y_pad)
                next.current_addr = current.current_addr + US;
        }
        // 切换到下一行
        else if (current.cnt_y < current.y_limit) {
            next.cnt_x = 0;
            next.cnt_y = current.cnt_y + 1U;
            next.current_x = 0;
            next.current_y = (current.current_y + 1U) & 63U;
            if (!y_pad)
                next.row_start_addr = current.row_start_addr + current.step_y_bytes;
            next.current_addr = next.row_start_addr;
        }
        // 切换到下一通道
        else if (current.cnt_c < current.c_limit) {
            next.cnt_x = 0;
            next.cnt_y = 0;
            next.cnt_c = current.cnt_c + 1U;
            next.current_x = next.current_y = 0;
            next.channel_start_addr = current.channel_start_addr + current.step_c_bytes;
            next.row_start_addr = current.channel_start_addr + current.step_c_bytes;
            next.current_addr = current.channel_start_addr + current.step_c_bytes;
        }
        // 最后一个逻辑位置已输出（RTL 217-221）
        else {
            next.cnt_x = 0;
            next.cnt_y = 0;
            next.cnt_c = 0;
            next.state = state_e::DONE;
            next.output.load_done_flag = true;
        }
    }

    // 4. DONE：返回空闲（阶段模型约定）
    else if (current.state == state_e::DONE) {
        next.cnt = 0;
        next.state = state_e::IDLE;
    }

    // 5. 统一提交寄存器
    current = next;
}

} // namespace brs
} // namespace gem5
