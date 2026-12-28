#ifndef __BRS_SAU_SCHEDULER_HH__
#define __BRS_SAU_SCHEDULER_HH__

#include <cstdint>

namespace gem5
{
namespace brs
{

// 核心状态机，与 RTL 编码一致
enum class registerfile_state_e : uint8_t {
    IDLE = 0,
    FIRST_LOAD = 1,
    REGISTER_LOAD = 2,
    TRANSPOSE_LOAD = 3,
    TRANSPOSE_CLIP = 4,
    REUSE_LOAD = 5,
    D_OUT = 6,
    REGISTER_UNLOAD = 7
};

// Instruction 状态机，与 RTL 编码一致
enum class ins_state_e : uint8_t {
    INS_IDLE = 0,
    FIRST_INS = 1,
    INS_LOOP = 2,
    INS_DONE = 3
};

// Scheduler 输入信号
struct SchedulerInput
{
    bool start = false;

    // CSR 配置参数
    uint8_t conv_kernal_i = 0;
    uint8_t reuse_mode_i = 0;
    uint8_t trans_mode_i = 0;
    uint8_t sa_flowmode_i = 0;
    uint8_t flow_times_i = 0;
    uint8_t ins_times_i = 0;
    bool shift_flag_i = false;

    // 各硬件模块的完成反馈
    bool load_done_flag = false;
    bool reuse_load_done_flag = false;
    bool register_load_done_flag = false;
    bool execute_finished = false;
    bool update_finished = false;
    bool write_finished = false;
    bool last_flow_time_clear_i = false;
};

// Scheduler 输出信号
struct SchedulerOutput
{
    registerfile_state_e core_state_o = registerfile_state_e::IDLE;
    uint8_t input_switch_o = 0;
    bool last_flow_time_o = false;
    bool last_ins_time_o = false;
    bool last_ins_time_clear_o = false;
    bool last_ins_flag_o = false;
    bool next_execute_start = false;
    bool flow_end_o = false;
    bool crossbar_done = false;
};

// Scheduler 内部寄存器
struct SchedulerState
{
    // 两套状态机
    registerfile_state_e cur_state = registerfile_state_e::IDLE;
    ins_state_e cur_ins_state = ins_state_e::INS_IDLE;

    // 启动、完成反馈与输入切换寄存器
    bool ins_valid = false;
    bool data_last_d = false;
    bool conv_reuse_flag_reg = false;
    uint8_t input_switch = 0;
    bool update_finished_pending = false;

    // 循环计数器
    uint8_t transload_state_cnt = 0;
    uint8_t flow_times_cnt = 0;
    uint8_t ins_times_cnt = 0;

    // 循环结束标记
    bool last_flow_time_valid = false;
    bool last_flow_time = false;
    bool last_ins_time = false;

    // 寄存器输出
    bool next_execute_start = false;
    bool crossbar_done = false;
    bool last_ins_time_clear_o = false;
    bool last_ins_flag_o = false;
};

class Scheduler
{
  public:
    static constexpr unsigned SA_SIZE = 32;

    void reset();
    SchedulerOutput evaluate(const SchedulerInput &input) const;
    void clock(const SchedulerInput &input);

    const SchedulerState &schedulerState() const { return current; }

  private:
    SchedulerState current{};
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_SCHEDULER_HH__
