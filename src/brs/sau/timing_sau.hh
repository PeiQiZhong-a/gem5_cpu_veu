#ifndef __BRS_SAU_TIMING_SAU_HH__
#define __BRS_SAU_TIMING_SAU_HH__

#include <array>
#include <cstdint>
#include <string_view>

#include "brs/sau/sau_endpoint.hh"
#include "brs/sau/scheduler.hh"
#include "brs/sau/register_addr.hh"
#include "brs/sau/mem_addr.hh"
#include "brs/sau/register_file_in.hh"
#include "brs/sau/feeder.hh"
#include "brs/sau/sa_feeder.hh"
#include "brs/sau/register_file_out.hh"

namespace gem5
{
namespace brs
{

// Baseline follows the measured Yinglong routing. Timing also includes
// proposed fixes for ABTD and wide output. See util/brs/yinglong_sau.
enum class SauBackend {
    Stub,
    Timing,
    Baseline,
    Invalid
};

constexpr SauBackend parseSauBackend(std::string_view backend_name)
{
    if (backend_name == "stub")
        return SauBackend::Stub;
    if (backend_name == "timing" || backend_name == "timing-experimental")
        return SauBackend::Timing;
    if (backend_name == "timing-baseline")
        return SauBackend::Baseline;

    return SauBackend::Invalid;
}

// Compact 元数据与对应的逻辑 token 保持对齐。
struct MemToken
{
    bool valid = false, zero = false, first = false, last = false, compact = false;
    uint8_t wrptr = 0;
};

// mem_ctrl 的请求侧输入
struct MemCtrlInput
{
    uint32_t register_rdaddr = 0;
    bool register_rdaddr_valid = false;
    bool register_rdaddr_last = false;
    uint32_t sram_mem_addr = 0;
    bool sram_rd_enable = false;
    bool sram_rdaddr_last = false;
    bool pw_zero_token_i = false;
    bool sram_wr_enable = false;
    uint32_t register_wraddr = 0;
    bool register_wraddr_valid = false;
    std::array<uint8_t, Sram256Bytes> core_register_data_in{};
    bool core_register_data_in_last = false;
    MemToken token{};
};

// 固定 SRAM 延迟下的读数据侧输出。保留真实协议响应对象，避免猜测数据字段名。
struct MemCtrlReadOutput
{
    SauMemoryResponse core_register_data_out{};
    bool core_register_data_out_valid = false;
    bool core_register_data_out_last = false;
    MemToken token{};
};

// SA_CORE.sv 默认 SRAM_DELAY=3；mem_ctrl.sv:54 STATE_DELAY=SRAM_DELAY+1
// C++ 数组下标 0..3 对应 RTL 寄存器级 1..4（RTL [0] 是组合信号）。
struct MemCtrlState
{
    static constexpr unsigned SRAM_DELAY = 3;
    static constexpr unsigned STATE_DELAY = SRAM_DELAY + 1;
    bool sram_enable = false;
    bool sram_rd_last = false;
    bool sram_wr_valid = false;
    bool sram_wr_last = false;
    std::array<bool, STATE_DELAY> sram_rdaddr_last_reg{};
    std::array<bool, STATE_DELAY> sram_rddata_valid_reg{};
    std::array<bool, STATE_DELAY> pw_zero_pipe{};
    std::array<MemToken, STATE_DELAY> token_pipe{};
    MemCtrlReadOutput read_output{};
    // 阶段诊断：预期的数据没有在固定时钟沿返回（非 RTL 信号）
    bool read_timing_error = false;
    bool read_source_error = false;
    uint32_t sram_addr = 0;
    uint32_t sram_wstrb = 0;
    std::array<uint8_t, Sram256Bytes> sram_wr_data{};
};

// Feeder 到 RF 的接口在时钟沿前采样。
struct RfFeederPort
{
    bool register_file_wvalid_o = false;
    RfBlock register_file_wdata_o{};
    bool register_file_rden_o = false;
};

class TimingSau : public SauEndpoint
{
  public:
    struct CsrState
    {
        std::array<uint64_t, SauSlotCount> shadow_cmd{};
        std::array<uint64_t, SauSlotCount> active_cmd{};
        std::array<uint64_t, SauSlotCount> pending_cmd{};
        bool pending_valid = false;
        bool handoff_pending = false;
        bool start_reg = false;
        bool busy = false;
        bool csr_ready_reg = false;
        uint16_t csr_addr_sampled = 0;
    };

    void reset() override;
    SauResponse evaluate() const override;
    void clock(const SauRequest &request) override;
    void clock(const SauRequest &request, const SchedulerInput &feedback);
    SauMemoryOutput evaluateMemory() const override;
    void clockMemory(const SauMemoryResponse &response) override;
    void clockTick(const SauRequest &request, const SauMemoryResponse &response) override;
    // 阶段测试入口：注入地址生成信号和完成反馈
    void clockTick(const SauRequest &request,
                   const SauMemoryResponse &response,
                   const SchedulerInput &feedback,
                   const MemCtrlInput &mem_ctrl_input);

    // 6.5 阶段联调：配置由测试提供，start 来自 CSR
    void clockTick(const SauRequest &request,
                   const SauMemoryResponse &response,
                   const SchedulerInput &feedback,
                   const MemCtrlInput &mem_ctrl_input,
                   const RegisterAddrInput &register_addr_input);

    const RegisterAddr::RegisterAddrState &registerAddrState() const
    {
        return register_addr.registerAddrState();
    }

    RegisterAddrOutput registerAddrOutput() const { return register_addr.evaluate(); }

    // 正常路径 + 尚未建模模块的人工反馈、写回输入。地址及 load_done 由模型产生。
    void clockLinkedTick(const SauRequest &request,
                         const SauMemoryResponse &response,
                         const SchedulerInput &feedback = {},
                         const MemCtrlInput &writeback = {},
                         const RfFeederPort *feeder_port_override = nullptr);
    // 使用实际 Feeder 的入口，保留旧联调入口供回归使用。
    void clockFeederTick(const SauRequest &request,
                         const SauMemoryResponse &response,
                         const SchedulerInput &feedback = {},
                         const MemCtrlInput &writeback = {});
    // 完整的单 tile INT8 路径，保留旧入口供回归使用。
    void clockGemmTick(const SauRequest &request, const SauMemoryResponse &response);

    SaFeederOutput evaluateSaFeeder() const { return sa_feeder_model.evaluate(); }

    SaFeederResourceState saFeederResourceState() const
    {
        return sa_feeder_model.resourceState();
    }

    SaEngineOutput evaluateSaEngine() const { return sa_feeder_model.engineOutput(); }

    RegisterFileOutOutput evaluateRegisterFileOut() const
    {
        return rf_out_model.evaluate();
    }

    FeederOutput evaluateFeeder() const { return feeder_model.evaluate(); }

    RegisterFileInOutput evaluateRegisterFileIn() const
    {
        return register_file_in.evaluate();
    }

    const RegisterFileIn::RegisterFileInState &registerFileInState() const
    {
        return register_file_in.registerFileInState();
    }

    const RfBlock &peekRegisterFileIn(uint8_t register_index) const
    {
        return register_file_in.peek(register_index);
    }

    RfFeederPort evaluateRfWriteBridge() const { return rf_write_bridge; }

    // 在提交命令前选择。设为 false 可对照原有的地址遍历方式。
    void setCorrectedMemAddr(bool enabled);
    // 实验性功能模式，尚未与原 RTL 调度逐拍核对。
    // 仅在提交命令前启用。命令执行期间禁止切换。
    void enableExperimentalModes(bool enabled);

    const MemAddr::MemAddrState &memAddrState() const { return mem_addr.memAddrState(); }

    const MemCtrlState &memCtrlState() const { return mem_ctrl; }

    MemCtrlReadOutput evaluateReadData() const { return mem_ctrl.read_output; }

    const CsrState &csrState() const { return current; }

    const SchedulerState &schedulerState() const { return scheduler.schedulerState(); }

    const SauMemoryResponse &lastMemoryResponse() const { return last_memory_response; }

  private:
    void clockLinkedImpl(const SauRequest &request,
                         const SauMemoryResponse &response,
                         const SchedulerInput &feedback,
                         const MemCtrlInput &writeback,
                         const RfFeederPort *feeder_port_override,
                         bool use_feeder_model);
    SchedulerInput makeSchedulerInput(const SchedulerInput &feedback) const;
    RegisterAddrInput makeRegisterAddrInput() const;
    MemAddrInput makeMemAddrInput(const SchedulerOutput &scheduler_output,
                                  const RegisterAddrOutput &register_address_output) const;
    RegisterFileInInput
    makeRegisterFileInInput(const SchedulerOutput &scheduler_output,
                            const RegisterAddrOutput &register_address_output,
                            const RfFeederPort &feeder_ports) const;
    void clockCsr(const SauRequest &request, bool flow_end);
    void clockMemCtrl(registerfile_state_e core_state,
                      const MemCtrlInput &input,
                      const SauMemoryResponse &response);

    CsrState current{};
    Scheduler scheduler{};
    RegisterAddr register_addr{};
    MemAddr mem_addr{};
    RegisterFileIn register_file_in{};
    Feeder feeder_model{};
    SaFeeder sa_feeder_model{};
    RegisterFileOut rf_out_model{};
    RegisterAddr unload_addr{};
    // 跟踪固定延迟的 SRAM 响应，等待最后一笔写请求实际返回 ACK。
    std::array<bool, 3> write_ack_pipe{}, last_ack_pipe{};
    bool final_write_ack = false, rf_write_done = false;
    unsigned write_requests = 0, write_responses = 0;
    // 普通模式下临时使用的一级 Feeder 写入连接，仅负责写入。
    RfFeederPort rf_write_bridge{};
    MemCtrlState mem_ctrl{};
    SauMemoryResponse last_memory_response{};
    bool experimental_modes = false;
    unsigned refill_started_target = 0;
    unsigned boundary_refill_target = 0;
    bool boundary_refill_started = false;
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_TIMING_SAU_HH__
