#ifndef __BRS_SAU_REGISTER_ADDR_HH__
#define __BRS_SAU_REGISTER_ADDR_HH__

#include <cstdint>

namespace gem5
{
namespace brs
{

struct RegisterAddrInput
{
    bool load_ins_valid_i = false;
    uint32_t register_base_addr_i = 0;
    uint16_t register_x_burst_i = 0;
    uint8_t register_y_step_i = 0;
    uint8_t register_y_cycle_i = 0;
    uint8_t register_c_step_i = 0;
    uint8_t register_c_cycle_i = 0;
    bool pw_mode_i = false;
    uint32_t pw_plane_bytes_i = 0;
    bool compact_mode_i = false;
    uint8_t pad_i = 0;
    uint8_t reg_valid_x_start_i = 0, reg_valid_x_end_i = 0;
    uint8_t reg_valid_y_start_i = 0, reg_valid_y_end_i = 0;
};

struct RegisterAddrOutput
{
    uint32_t register_rdaddr_o = 0;
    bool register_rdaddr_valid_o = false;
    bool register_rdaddr_last_o = false;
    uint8_t register_wrptr_o = 0;
    bool register_padding_flag_o = false;
    bool load_done_flag = false;
    bool register_token_valid_o = false;
    bool register_zero_flag_o = false;
    bool register_first_token_o = false;
    bool register_token_last_o = false;
    uint8_t register_compact_wrptr_o = 0;
    bool register_compact_mode_o = false;
};

// 生成横向操作数读取地址，同一地址生成器也用于结果卸载。
// 状态编码沿用 RTL 定义，WAIT_FLOW 暂不使用。
class RegisterAddr
{
  public:
    enum class state_e : uint8_t {
        IDLE = 0,
        RUNNING = 1,
        WAIT_FLOW = 3,
        DONE = 2
    };
    static constexpr uint32_t US = 32;

    struct RegisterAddrState
    {
        state_e state = state_e::IDLE;
        uint16_t burst_limit = 0;
        uint8_t y_limit = 0;
        uint8_t c_limit = 0;
        uint32_t step_y_bytes = 0;
        uint32_t step_c_bytes = 0;
        uint16_t cnt_x = 0;
        uint8_t cnt_y = 0;
        uint8_t cnt_c = 0;
        uint8_t cnt = 0;
        uint8_t current_x = 0, current_y = 0;
        uint16_t compact_write_count = 0;
        uint32_t current_addr = 0;
        uint32_t row_start_addr = 0;
        uint32_t channel_start_addr = 0;
        RegisterAddrOutput output{};
    };

    void reset();
    RegisterAddrOutput evaluate() const;
    void clock(const RegisterAddrInput &input);

    const RegisterAddrState &registerAddrState() const { return current; }

  private:
    RegisterAddrState current{};
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_REGISTER_ADDR_HH__
