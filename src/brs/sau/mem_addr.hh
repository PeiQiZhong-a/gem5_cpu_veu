#ifndef __BRS_SAU_MEM_ADDR_HH__
#define __BRS_SAU_MEM_ADDR_HH__

#include <cstdint>

#include "brs/sau/scheduler.hh"

namespace gem5
{
namespace brs
{

struct MemAddrInput
{
    bool start = false;
    bool pw_mode_i = false;
    uint8_t pw_channels_i = 0;
    uint32_t pw_weight_stride_i = 0;

    // 来自 Scheduler 和 RegisterAddr 的输入
    registerfile_state_e core_state = registerfile_state_e::IDLE;
    uint8_t input_switch = 0;
    bool last_flow_time = false;
    bool load_start_flag = false;
    bool hold_flow_start = false; // 实验性的资源反压控制
    bool register_rdaddr_valid = false;
    bool register_rdaddr_last = false;

    // 来自 CSR 的配置
    uint32_t register_base_addr_i = 0;
    uint8_t register_x_step_i = 0;
    uint8_t register_x_burst_i = 0;
    uint8_t register_y_step_i = 0;
    uint8_t register_y_cycle_i = 0;
    uint8_t register_flow_step_i = 0;
    uint8_t register_flow_cycle_i = 0;
    uint8_t register_ins_step_i = 0;
    uint8_t register_ins_cycle_i = 0;
    uint32_t bias_address_i = 0;
    uint8_t conv_kernal_i = 0;
    uint8_t reuse_mode_i = 0;
    uint8_t flow_times_i = 0;
    uint8_t pe_work_mode_i = 0;
    bool shift_flag_i = false;
};

struct MemAddrOutput
{
    uint32_t sram_mem_addr = 0;
    bool sram_rd_enable = false;
    bool sram_rdaddr_last = false;
    bool load_done_flag = false;
    bool pw_zero_token_o = false;
};

// 生成纵向操作数 SRAM 读地址和偏置读取请求。
class MemAddr
{
  public:
    enum class addr_state_e : uint8_t {
        IDLE = 0,
        WAIT_TRIG = 1,
        RUNNING = 2,
        DONE = 3
    };

    enum class wait_type_e : uint8_t {
        STEP_NONE = 0,
        STEP_FLOW = 1,
        STEP_INS = 2
    };
    static constexpr unsigned WAIT_NUM = 9;

    struct MemAddrState
    {
        uint8_t reuse_mode = 0;
        uint32_t step_x_bytes = 0;
        uint32_t step_y_bytes = 0;
        uint32_t step_f_bytes = 0;
        uint32_t step_i_bytes = 0;
        uint16_t mul_y_x_reg = 0;
        uint16_t mul_f_y_reg = 0;
        uint8_t ins_step_tmp = 0;
        bool start_d1 = false;

        // 对应 RTL 61-67、321-338 行的配置和延迟控制信号。
        uint32_t bias_address = 0;
        uint8_t pe_work_mode = 0;
        registerfile_state_e core_state_delay = registerfile_state_e::IDLE;
        bool load_start_flag_d = false;
        bool flow_start_pending = false;
        bool rdaddr_last_d1 = false;
        bool last_flow_time_d1 = false;
        bool bias_addition = false;

        // 对应 RTL 174-215 行的遍历状态。
        addr_state_e state = addr_state_e::IDLE;
        wait_type_e next_step_type = wait_type_e::STEP_NONE;
        uint8_t x_limit_m1 = 0, y_limit_m1 = 0, f_limit_m1 = 0, i_limit_m1 = 0;
        uint8_t cnt_x = 0, cnt_y = 0, cnt_f = 0, cnt_i = 0;
        uint32_t current_addr = 0, row_start_addr = 0;
        uint32_t flow_start_addr = 0, ins_start_addr = 0;
        bool vertical_cnt_valid = false;
        bool vertical_cnt_last = false;
        bool last_load_done_flag = false;

        // 对应 RTL 343-382 行的输出寄存器和等待计数器。
        uint32_t mem_addr = 0;
        bool rd_enable = false;
        bool rdaddr_last = false;
        bool pw_zero_token_o = false;
        uint8_t test_cnt = 0;
        bool test_cnt_valid = false;
    };

    // 普通 GEMM 的功能修正开关。设为 false 时采用原有的 RTL 式遍历。
    void setCorrectedTraversal(bool use_corrected_traversal)
    {
        corrected_traversal = use_corrected_traversal;
    }

    void reset();
    MemAddrOutput evaluate(const MemAddrInput &input) const;
    void clock(const MemAddrInput &input);

    const MemAddrState &memAddrState() const { return current; }

  private:
    struct CombSignals
    {
        bool bias_start = false;
        bool vertical_cnt_start = false;
        bool flow_start_request = false;
        bool test_cnt_clear = false;
        bool load_done_flag = false;
    };

    CombSignals calcControl(const MemAddrInput &input) const;
    MemAddrState current{};
    bool corrected_traversal = true;
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_MEM_ADDR_HH__
