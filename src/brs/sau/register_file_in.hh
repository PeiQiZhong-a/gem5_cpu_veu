#ifndef __BRS_SAU_REGISTER_FILE_IN_HH__
#define __BRS_SAU_REGISTER_FILE_IN_HH__

#include <array>
#include <bitset>
#include <cstdint>

#include "brs/sau/scheduler.hh"

namespace gem5
{
namespace brs
{

using RfBlock = std::array<uint8_t, 32>;

// 写入侧和读取侧的输入。
struct RegisterFileInInput
{
    registerfile_state_e core_state_i = registerfile_state_e::IDLE;
    bool pad_flag_i = false;
    bool register_clear_flag_i = false;
    uint8_t data_i_ptr = 0;
    uint8_t pad_i = 0;
    bool EN_i = false;
    RfBlock data_i{};
    // Compact token 的元数据。
    bool data_compact_i = false;
    bool data_zero_i = false;
    bool data_first_i = false;
    bool data_token_last_i = false;
    uint8_t data_compact_ptr_i = 0;
    uint8_t window_byte_offset_i = 0;

    // 读取侧配置和控制。
    uint8_t conv_kernal_i = 0;
    uint8_t reuse_mode_i = 0;
    bool data_rden_i = false;
    bool force_refill = false;
    uint8_t internal_x_step_i = 0, internal_x_burst_i = 0;
    uint8_t internal_y_step_i = 0, internal_y_burst_i = 0;
    uint8_t internal_flow_step_i = 0, internal_flow_burst_i = 0;
    uint8_t internal_ins_step_i = 0, internal_ins_burst_i = 0;
    uint8_t internal_ins_base_i = 0;

    // Pointwise 逐点卷积的读地址生成。
    bool pw_mode_i = false;
    uint16_t pw_width_blocks_i = 0;
    uint8_t pw_spatial_block_i = 0;
    uint8_t pw_channels_i = 0;
};

struct RegisterFileInOutput
{
    RfBlock data_o{};
    bool data_valid_o = false;
    bool data_last_o = false;
    bool data_x_continue_o = false;
    bool compact_rf_load_done_o = false;
};

class RegisterFileIn
{
  public:
    static constexpr unsigned REGDEPTH = 256;
    static constexpr unsigned PAD_DELAY = 7;

    enum class ReadState : uint8_t {
        IDLE = 0,
        BURST = 1
    };

    struct ControlStage
    {
        registerfile_state_e core_state = registerfile_state_e::IDLE;
        bool pad_flag = false;
        uint8_t data_ptr = 0;
        bool clear = false;
    };

    struct RegisterFileInState
    {
        // C++ 下标 0..6 对应 RTL 的第 1..7 级。
        std::array<ControlStage, PAD_DELAY> pipe{};
        RfBlock prev_data_q{};
        RfBlock padding_shifted_data{};
        bool padding_shifted_valid = false;
        bool compact_after_shifter = false;
        bool first_after_shifter = false;
        bool token_last_after_shifter = false;
        uint8_t compact_ptr_after_shifter = 0;
        std::bitset<REGDEPTH> register_avail_label{};

        // 读状态机和输出寄存器，对应 RTL 246-374 行。
        ReadState state = ReadState::IDLE;
        uint8_t cnt_x = 0, cnt_y = 0, cnt_flow = 0, cnt_ins = 0;
        uint8_t addr_current = 0, addr_y_base = 0;
        uint8_t addr_flow_base = 0, addr_ins_base = 0;
        bool all_done_o = false;
        bool pw_zero_d = false;
        bool register_out_valid = false;
        bool data_valid_o = false;
        bool data_last_o = false;
        bool data_x_continue_o = false;
        // 调试用，记录采样到的 RTL 指针断言条件。
        bool read_ptr_out_of_range = false;
    };

    void reset();
    RegisterFileInOutput evaluate() const;
    void clock(const RegisterFileInInput &input);

    const RegisterFileInState &registerFileInState() const { return current; }

    // 仅供调试读取，无对应的 RTL 组合读端口。
    const RfBlock &peek(uint8_t register_index) const { return storage[register_index]; }

  private:
    struct ReadControl
    {
        bool active = false;
        bool end_x = false, end_y = false, end_flow = false, end_ins = false;
        bool concat = false, pw_zero = false;
        uint8_t next_base_addr = 0;
        uint16_t rd_ptr_wide = 0;
        uint8_t rd_ptr = 0;
    };

    ReadControl calcRead(const RegisterFileInInput &input) const;
    void advanceRead(const ReadControl &read_control,
                     const RegisterFileInInput &input,
                     RegisterFileInState &next) const;
    bool writeValid() const;
    uint8_t writePtr() const;
    static RfBlock shiftBlock(const RfBlock &input_data,
                              const RfBlock &previous_data,
                              unsigned padding_bytes,
                              bool first_block);

    RegisterFileInState current{};
    // C++ 模型将存储初始化为零，reset() 保留其中的数据。
    std::array<RfBlock, REGDEPTH> storage{};
    RfBlock sram_rdata{};
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_REGISTER_FILE_IN_HH__
