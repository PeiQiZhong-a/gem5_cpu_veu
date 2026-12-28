#include "brs/sau/timing_sau.hh"

#include <stdexcept>
#include <utility>

namespace gem5
{
namespace brs
{
namespace
{

constexpr unsigned NoTranspose = 0;
constexpr unsigned TransposeA = 1;
constexpr unsigned TransposeB = 2;
constexpr unsigned Abdt = 3;
constexpr unsigned NoReuse = 0;
constexpr unsigned ReuseA = 1;
constexpr unsigned ReuseB = 2;

constexpr uint32_t field(uint64_t value, unsigned first_bit, unsigned bit_count)
{
    return (value >> first_bit) & ((1ULL << bit_count) - 1);
}

using CommandRegisters = std::array<uint64_t, SauSlotCount>;

const CommandRegisters &visibleCommand(const TimingSau::CsrState &state)
{
    const bool use_active = state.busy || state.start_reg || state.handoff_pending;
    return use_active ? state.active_cmd : state.shadow_cmd;
}

// REG4 的字段对应 csr.sv 中送往各模块的配置端口。
struct OperationConfig
{
    explicit OperationConfig(uint64_t reg4)
        : transpose_mode(field(reg4, 0, 2)), register_mode(field(reg4, 2, 2)),
          reuse_mode(field(reg4, 4, 2)), pe_work_mode(field(reg4, 6, 2)),
          flow_mode(field(reg4, 8, 2)), kernel_size(field(reg4, 10, 3)),
          stride(1 + field(reg4, 13, 1)), wide_output(field(reg4, 14, 1) != 0),
          shift_amount(field(reg4, 15, 5)), flow_count(field(reg4, 20, 6)),
          rf_offset(field(reg4, 26, 6)), bias_address(field(reg4, 32, 32))
    {}

    unsigned transpose_mode;
    unsigned register_mode;
    unsigned reuse_mode;
    unsigned pe_work_mode;
    unsigned flow_mode;
    unsigned kernel_size;
    unsigned stride;
    bool wide_output;
    unsigned shift_amount;
    unsigned flow_count;
    unsigned rf_offset;
    uint32_t bias_address;

    bool isPointwise() const
    {
        return kernel_size == 1 && pe_work_mode == 0 && register_mode == 0;
    }

    bool isConvolution() const
    {
        return pe_work_mode == 1 &&
               (kernel_size == 3 || kernel_size == 5 || kernel_size == 7);
    }

    bool isDepthwiseRegister() const { return register_mode == 2; }
    bool isCompact() const { return register_mode == 3; }
    bool usesFullArray() const
    {
        return register_mode == 0 || (!wide_output && register_mode == 1);
    }

    bool retainsAccumulators() const { return (flow_mode & 2U) != 0; }
    bool hasBias() const { return bias_address != 0; }

    // 单指令 ABDT 也要经过 TRANSPOSE_LOAD，预读一帧 A。
    // 多指令 ABDT 和 ABTD 的候选调度仍单独处理。
    // 计算阵列仍接收 CSR 中的原始转置模式。
    unsigned scheduledTranspose(bool experimental_modes, uint64_t reg5) const
    {
        if (experimental_modes && transpose_mode == TransposeB)
            return TransposeA;
        if (experimental_modes && transpose_mode == Abdt && field(reg5, 56, 6) > 1)
            return NoTranspose;
        return transpose_mode;
    }

    unsigned arrayInstructionCount(unsigned instruction_count, bool experimental_modes) const
    {
        const bool multiple_instructions =
            isConvolution() || transpose_mode == TransposeA ||
            (experimental_modes && (transpose_mode == TransposeB || transpose_mode == Abdt));
        return multiple_instructions ? instruction_count : 1;
    }
};

uint32_t pointwisePlaneBytes(uint64_t reg3)
{
    return field(reg3, 0, 8) | (field(reg3, 14, 8) << 8) |
           (field(reg3, 32, 8) << 16) | (field(reg3, 46, 8) << 24);
}

uint32_t pointwiseWeightStrideBytes(uint64_t reg5)
{
    return field(reg5, 0, 8) | (field(reg5, 14, 8) << 8) |
           (field(reg5, 32, 8) << 16) | (field(reg5, 48, 8) << 24);
}

bool isSramAligned(uint32_t byte_address)
{
    return byte_address % Sram256Bytes == 0;
}

// REG2 的横向取数配置。x/y 的起止坐标指定带填充窗口中的有效区域。
struct HorizontalLoadConfig
{
    explicit HorizontalLoadConfig(uint64_t reg2)
        : x_burst(field(reg2, 32, 6)), y_step(field(reg2, 38, 8)),
          y_cycles(field(reg2, 46, 6)), channel_step(field(reg2, 52, 8)),
          channels(field(reg2, 24, 8)), pad(field(reg2, 60, 4)),
          x_start(field(reg2, 12, 6)), x_end(field(reg2, 18, 6)),
          y_start(field(reg2, 0, 6)), y_end(field(reg2, 6, 6)),
          pointwise_width_blocks(field(reg2, 0, 9)),
          pointwise_spatial_block(field(reg2, 9, 8))
    {}

    unsigned x_burst, y_step, y_cycles, channel_step, channels, pad;
    unsigned x_start, x_end, y_start, y_end;
    unsigned pointwise_width_blocks, pointwise_spatial_block;

    bool validYRange(unsigned kernel_size) const
    {
        return y_start <= y_end && y_end < kernel_size;
    }
};

// REG3 和 REG6 的步长与突发长度含义相同，位布局不同。
struct RfTraversal
{
    unsigned x_step, y_step, flow_step, instruction_step;
    unsigned x_burst, y_burst, flow_burst, instruction_burst;
};

RfTraversal inputRfTraversal(uint64_t reg3)
{
    return {field(reg3, 0, 8), field(reg3, 14, 8), field(reg3, 32, 8), field(reg3, 46, 8),
            field(reg3, 8, 6), field(reg3, 22, 6), field(reg3, 40, 6), field(reg3, 54, 6)};
}

RfTraversal outputRfTraversal(uint64_t reg6)
{
    return {field(reg6, 0, 8), field(reg6, 8, 8), field(reg6, 16, 8), field(reg6, 24, 8),
            field(reg6, 32, 6), field(reg6, 38, 6), field(reg6, 44, 6), field(reg6, 50, 6)};
}

struct VerticalLoadConfig
{
    explicit VerticalLoadConfig(uint64_t reg5)
        : x_step(field(reg5, 0, 8)), x_burst(field(reg5, 8, 6)),
          y_step(field(reg5, 14, 8)), y_cycles(field(reg5, 22, 6)),
          flow_step(field(reg5, 32, 8)), flow_cycles(field(reg5, 40, 8)),
          instruction_step(field(reg5, 48, 8)), instructions(field(reg5, 56, 6)),
          reserved_zero(field(reg5, 28, 4) == 0 && field(reg5, 62, 2) == 0)
    {}

    unsigned x_step, x_burst, y_step, y_cycles, flow_step, flow_cycles;
    unsigned instruction_step, instructions;
    bool reserved_zero;
};

struct WritebackConfig
{
    WritebackConfig(uint64_t reg6, uint64_t reg7)
        : address(field(reg7, 32, 32)), x_burst(field(reg7, 0, 6)),
          y_step(field(reg7, 6, 8)), y_cycles(field(reg7, 14, 6)),
          channel_step(field(reg7, 20, 8)), channels(field(reg6, 56, 8))
    {}

    uint32_t address;
    unsigned x_burst, y_step, y_cycles, channel_step, channels;
};

void validateLaunch(const CommandRegisters &command, const OperationConfig &operation,
                    bool experimental_modes);

} // namespace

void TimingSau::enableExperimentalModes(bool enabled)
{
    if (current.busy || current.start_reg || current.pending_valid ||
        current.handoff_pending || sa_feeder_model.hasRetained())
        throw std::logic_error(
            "cannot switch mode experiment while a command or retained state is active");
    experimental_modes = enabled;
}

void TimingSau::setCorrectedMemAddr(bool enabled)
{
    if (current.busy || current.start_reg || current.pending_valid ||
        current.handoff_pending || sa_feeder_model.hasRetained())
        throw std::logic_error(
            "cannot change MemAddr traversal while a command or retained state is active");
    mem_addr.setCorrectedTraversal(enabled);
}

void TimingSau::reset()
{
    current = CsrState{};
    scheduler.reset();
    register_addr.reset();
    mem_addr.reset();
    register_file_in.reset();
    feeder_model.reset();
    sa_feeder_model.reset();
    rf_out_model.reset();
    unload_addr.reset();
    write_ack_pipe = {};
    last_ack_pipe = {};
    final_write_ack = rf_write_done = false;
    write_requests = write_responses = 0;
    refill_started_target = 0;
    boundary_refill_target = 0;
    boundary_refill_started = false;
    rf_write_bridge = RfFeederPort{};
    mem_ctrl = MemCtrlState{};
    last_memory_response = SauMemoryResponse{};
}

SauResponse TimingSau::evaluate() const
{
    SauResponse response{};
    response.valid = current.csr_ready_reg;
    const uint16_t csr_addr = current.csr_addr_sampled;

    if (!isSauCsr(csr_addr)) {
        return response;
    }

    const unsigned csr_addr_reg = (csr_addr - SauCsrBase) / 2;
    const bool csr_addr_last = (csr_addr & 1U) != 0;
    const uint64_t register_value = current.shadow_cmd[csr_addr_reg];
    uint32_t csr_rdata_live =
        static_cast<uint32_t>(register_value >> (csr_addr_last ? 32 : 0));

    // 对应 CSR 读回字段与 REG7 状态位
    if (csr_addr_reg == 2) {
        csr_rdata_live &= 0x0FFFFFFFU;
    }
    else if (csr_addr_reg == 4) {
        csr_rdata_live &= csr_addr_last ? 0x3FFFFFFFU : 0x0FFFFFFFU;
    }
    else if (csr_addr_reg == 6 && !csr_addr_last) {
        csr_rdata_live &= 0x0FFFFFFFU;
        const bool occupied = current.busy || current.start_reg || current.pending_valid ||
                              current.handoff_pending;
        csr_rdata_live |= uint32_t(occupied) << 31;
        csr_rdata_live |= uint32_t(current.pending_valid) << 30;
        csr_rdata_live |= uint32_t(!current.pending_valid) << 29;
    }

    response.readData = csr_rdata_live;
    return response;
}

SchedulerInput TimingSau::makeSchedulerInput(const SchedulerInput &feedback) const
{
    SchedulerInput input = feedback;

    // 根据当前命令状态选择配置来源
    const auto &visible_cmd = visibleCommand(current);
    const OperationConfig operation(visible_cmd[3]);

    // CSR 到 Scheduler 的配置连接
    input.start = current.start_reg;
    input.conv_kernal_i = operation.kernel_size;
    input.reuse_mode_i = operation.reuse_mode;
    input.trans_mode_i = operation.scheduledTranspose(experimental_modes, visible_cmd[4]);
    input.sa_flowmode_i = operation.flow_mode;
    input.flow_times_i = operation.flow_count;
    input.ins_times_i = field(visible_cmd[4], 56, 6);
    input.shift_flag_i = operation.wide_output;

    return input;
}

RegisterAddrInput TimingSau::makeRegisterAddrInput() const
{
    RegisterAddrInput input{};
    const auto &visible_cmd = visibleCommand(current);
    const HorizontalLoadConfig load(visible_cmd[1]);
    const OperationConfig operation(visible_cmd[3]);

    // csr.sv: 667, 669, 703-707
    input.load_ins_valid_i = current.start_reg;
    input.register_base_addr_i = field(visible_cmd[0], 0, 32);
    input.register_x_burst_i = load.x_burst;
    input.register_y_step_i = load.y_step;
    input.register_y_cycle_i = load.y_cycles;
    input.register_c_step_i = load.channel_step;
    input.register_c_cycle_i = load.channels;

    // REG2 低位在 PW 模式下用于编码整行的块数。
    input.pad_i = load.pad;
    input.reg_valid_y_start_i = load.y_start;
    input.reg_valid_y_end_i = load.y_end;
    input.reg_valid_x_start_i = load.x_start;
    input.reg_valid_x_end_i = load.x_end;
    if (operation.isPointwise()) {
        input.pw_mode_i = true;
        input.pw_plane_bytes_i = pointwisePlaneBytes(visible_cmd[2]);
        input.register_x_burst_i = load.pointwise_width_blocks;
    }
    input.compact_mode_i = operation.isCompact();
    return input;
}

// 6.7.3：CSR + Scheduler + RegisterAddr -> MemAddr，均使用沿前信号。
MemAddrInput
TimingSau::makeMemAddrInput(const SchedulerOutput &scheduler_output,
                            const RegisterAddrOutput &register_address_output) const
{
    MemAddrInput input{};
    const auto &visible_cmd = visibleCommand(current);
    const OperationConfig operation(visible_cmd[3]);
    const VerticalLoadConfig load(visible_cmd[4]);

    // csr.sv: 667-682, 695-702
    input.start = current.start_reg;
    input.register_base_addr_i = field(visible_cmd[0], 32, 32);
    input.register_x_step_i = load.x_step;
    input.register_x_burst_i = load.x_burst;
    input.register_y_step_i = load.y_step;
    input.register_y_cycle_i = load.y_cycles;
    input.register_flow_step_i = load.flow_step;
    input.register_flow_cycle_i = load.flow_cycles;
    input.register_ins_step_i = load.instruction_step;
    input.register_ins_cycle_i = load.instructions;
    input.bias_address_i = operation.bias_address;
    input.pe_work_mode_i = operation.pe_work_mode;
    input.conv_kernal_i = operation.kernel_size;
    input.reuse_mode_i = operation.reuse_mode;
    input.flow_times_i = operation.flow_count;
    input.shift_flag_i = operation.wide_output;
    input.pw_mode_i = operation.isPointwise();
    input.pw_channels_i = field(visible_cmd[1], 24, 8);
    input.pw_weight_stride_i = pointwiseWeightStrideBytes(visible_cmd[4]);

    // SA_CORE.sv: 333-340，连接调度状态及横向读地址标志。
    input.core_state = scheduler_output.core_state_o;
    input.input_switch = scheduler_output.input_switch_o;
    input.last_flow_time = scheduler_output.last_flow_time_o;
    input.load_start_flag = scheduler_output.next_execute_start;
    input.register_rdaddr_valid = register_address_output.register_rdaddr_valid_o;
    input.register_rdaddr_last = register_address_output.register_rdaddr_last_o;
    return input;
}

// CSR 译码见 csr.sv 686-694、728-731，连线见 SA_CORE.sv 455-487。
RegisterFileInInput
TimingSau::makeRegisterFileInInput(const SchedulerOutput &scheduler_output,
                                   const RegisterAddrOutput &register_address_output,
                                   const RfFeederPort &feeder_ports) const
{
    RegisterFileInInput input{};
    const auto &visible_cmd = visibleCommand(current);
    const HorizontalLoadConfig load(visible_cmd[1]);
    const RfTraversal input_rf = inputRfTraversal(visible_cmd[2]);
    const OperationConfig operation(visible_cmd[3]);
    input.pw_mode_i = operation.isPointwise();
    input.pw_width_blocks_i = load.pointwise_width_blocks;
    input.pw_spatial_block_i = load.pointwise_spatial_block;
    input.pw_channels_i = load.channels;
    input.pad_i = load.pad;
    input.internal_x_step_i = input_rf.x_step;
    input.internal_x_burst_i = input_rf.x_burst;
    input.internal_y_step_i = input_rf.y_step;
    input.internal_y_burst_i = input_rf.y_burst;
    input.internal_flow_step_i = input_rf.flow_step;
    input.internal_flow_burst_i = input_rf.flow_burst;
    input.internal_ins_step_i = input_rf.instruction_step;
    input.internal_ins_burst_i = input_rf.instruction_burst;
    input.internal_ins_base_i = operation.isCompact() ? 0 : operation.rf_offset;
    input.window_byte_offset_i = operation.isCompact() ? operation.rf_offset & 31U : 0;
    input.conv_kernal_i = operation.kernel_size;
    input.reuse_mode_i = operation.reuse_mode;
    input.core_state_i = scheduler_output.core_state_o;
    input.register_clear_flag_i = scheduler_output.last_ins_time_clear_o;
    input.pad_flag_i = register_address_output.register_padding_flag_o;
    input.data_i_ptr = register_address_output.register_wrptr_o;
    input.EN_i = feeder_ports.register_file_wvalid_o;
    input.data_i = feeder_ports.register_file_wdata_o;
    input.data_rden_i = feeder_ports.register_file_rden_o;
    return input;
}

void TimingSau::clock(const SauRequest &request)
{
    clockTick(request, {});
}

void TimingSau::clock(const SauRequest &request, const SchedulerInput &feedback)
{
    clockTick(request, {}, feedback, {});
}

void TimingSau::clockCsr(const SauRequest &request, bool flow_end)
{
    CsrState next = current;
    next.csr_ready_reg = false;

    const bool csr_we = request.csrWrite;
    const bool csr_re = request.csrRead;
    const uint16_t csr_addr = request.csrAddr;
    const uint64_t csr_wdata = request.writeData;
    next.csr_addr_sampled = csr_addr;

    const bool command_occupied =
        current.busy || current.start_reg || current.handoff_pending;

    // 1. 当前任务结束
    if (flow_end) {
        next.busy = false;
        next.csr_ready_reg = csr_re;
        next.start_reg = false;

        if (current.pending_valid) {
            next.active_cmd = current.pending_cmd;
            next.pending_valid = false;
            next.handoff_pending = true;
        }
        else {
            next.handoff_pending = false;
        }
    }

    // 2. 完成命令交接
    else if (current.handoff_pending) {
        next.handoff_pending = false;
        next.start_reg = true;
        next.csr_ready_reg = csr_re;
    }

    // 3. Start 转换为 Busy
    else if (current.start_reg) {
        next.busy = true;
        next.start_reg = false;
        next.csr_ready_reg = csr_re;
    }

    // 4. 处理 CSR 写入
    else if (csr_we && isSauCsr(csr_addr)) {
        const unsigned csr_addr_reg = (csr_addr - SauCsrBase) / 2;
        next.shadow_cmd[csr_addr_reg] = csr_wdata;

        // 普通配置写入
        if (csr_addr_reg != SauSlotCount - 1 || ((csr_wdata >> 31) & 1U) == 0) {
            next.csr_ready_reg = true;
        }
        // 空闲时提交到 Active
        else if (!command_occupied) {
            next.active_cmd = current.shadow_cmd;
            next.active_cmd[6] = csr_wdata;
            next.pending_valid = false;
            next.start_reg = true;
            next.csr_ready_reg = true;
        }
        // 忙碌时提交到 Pending
        else if (!current.pending_valid) {
            next.pending_cmd = current.shadow_cmd;
            next.pending_cmd[6] = csr_wdata;
            next.pending_valid = true;
            next.csr_ready_reg = true;
        }
        // Pending 已满
        else {
            next.csr_ready_reg = false;
        }
    }

    // 5. 处理 CSR 读取
    else if (csr_re && isSauCsr(csr_addr)) {
        next.csr_ready_reg = true;
    }

    // 统一提交下一状态
    current = next;
}

// 6.8：请求输出、Valid/Last 延迟链及读数据输出寄存器同拍更新。
void TimingSau::clockMemCtrl(registerfile_state_e core_state, const MemCtrlInput &input,
                             const SauMemoryResponse &response)
{
    MemCtrlState next = mem_ctrl;

    // RTL mem_ctrl.sv: 73-104，输入为两路原始地址标志的 OR。
    next.sram_rdaddr_last_reg[0] = input.register_rdaddr_last || input.sram_rdaddr_last;
    next.sram_rddata_valid_reg[0] =
        input.register_rdaddr_valid || input.sram_rd_enable || input.pw_zero_token_i;
    next.pw_zero_pipe[0] = input.pw_zero_token_i;
    next.token_pipe[0] = input.token;
    for (unsigned stage = 1; stage < MemCtrlState::STATE_DELAY; ++stage) {
        next.sram_rdaddr_last_reg[stage] = mem_ctrl.sram_rdaddr_last_reg[stage - 1];
        next.sram_rddata_valid_reg[stage] = mem_ctrl.sram_rddata_valid_reg[stage - 1];
        next.pw_zero_pipe[stage] = mem_ctrl.pw_zero_pipe[stage - 1];
        next.token_pipe[stage] = mem_ctrl.token_pipe[stage - 1];
    }

    // 参见 RTL 125-142 行。虚拟零 token 属于有效的逻辑数据，
    // 无须等待物理 SRAM 响应，其元数据和数据在同一拍对齐。
    const auto token = mem_ctrl.token_pipe.back();
    const bool logical_valid =
        token.compact ? token.valid : mem_ctrl.sram_rddata_valid_reg.back();
    const bool virtual_zero = token.compact ? token.zero : mem_ctrl.pw_zero_pipe.back();
    const bool expected_read = logical_valid && !virtual_zero;
    const bool matched = logical_valid && (virtual_zero || response.valid);
    next.read_output = {};
    if (matched && !virtual_zero)
        next.read_output.core_register_data_out = response;
    next.read_output.core_register_data_out.valid = matched;
    // 参见 RTL mem_ctrl.sv 125-137 行。逻辑 Valid/Last 由延迟链产生。
    // 物理 SRAM 响应另外检查。若预期响应缺失，
    // clockGemmTick 会报告仿真错误。
    next.read_output.core_register_data_out_valid = logical_valid;
    next.read_output.core_register_data_out_last =
        token.compact ? token.last : mem_ctrl.sram_rdaddr_last_reg.back();
    if (token.compact)
        next.read_output.token = token;
    if (expected_read && !response.valid)
        next.read_timing_error = true;
    if (virtual_zero && response.valid)
        next.read_source_error = true;

    // RTL 144-175：读优先，按沿前 core_state 选择地址。
    if (input.sram_rd_enable || input.register_rdaddr_valid) {
        next.sram_wstrb = 0;
        if (core_state == registerfile_state_e::REGISTER_LOAD) {
            next.sram_enable = input.register_rdaddr_valid;
            next.sram_addr = input.register_rdaddr;
            next.sram_rd_last = input.register_rdaddr_last;
        }
        else {
            next.sram_enable = input.sram_rd_enable;
            next.sram_addr = input.sram_mem_addr;
            next.sram_rd_last = input.sram_rdaddr_last;
        }
        // 原 RTL 是 OR 标志而非请求握手。阶段诊断检查来源冲突/选中无效。
        if (!next.sram_enable || (input.sram_rd_enable && input.register_rdaddr_valid) ||
            input.sram_wr_enable || input.pw_zero_token_i ||
            (input.token.compact && input.token.zero)) {
            next.read_source_error = true;
        }
    }
    else if (input.sram_wr_enable) {
        next.sram_wr_valid = input.register_wraddr_valid;
        next.sram_enable = input.register_wraddr_valid;
        next.sram_addr = input.register_wraddr;
        next.sram_wr_last = input.core_register_data_in_last;
        next.sram_wr_data = input.core_register_data_in;
        next.sram_wstrb = 0xFFFFFFFFU;
    }
    else {
        // 只清请求寄存器；不能把尚在传输中的返回标志链一起清掉。
        next.sram_addr = 0;
        next.sram_enable = false;
        next.sram_rd_last = false;
        next.sram_wr_data = {};
        next.sram_wr_valid = false;
        next.sram_wstrb = 0;
        next.sram_wr_last = false;
    }
    mem_ctrl = next;
}

SauMemoryOutput TimingSau::evaluateMemory() const
{
    SauMemoryOutput output{};

    // SRAM 请求端口：只读取当前输出寄存器
    output.request.valid = mem_ctrl.sram_enable;
    output.request.address = mem_ctrl.sram_addr;
    output.request.writeStrobe = mem_ctrl.sram_wstrb;
    output.request.writeData = mem_ctrl.sram_wr_data;

    output.crossbarStart = current.start_reg;
    output.crossbarDone = scheduler.schedulerState().crossbar_done;

    return output;
}

void TimingSau::clockMemory(const SauMemoryResponse &response)
{
    last_memory_response = response.valid ? response : SauMemoryResponse{};
}

void TimingSau::clockTick(const SauRequest &request, const SauMemoryResponse &response)
{
    clockGemmTick(request, response);
}

void TimingSau::clockTick(const SauRequest &request, const SauMemoryResponse &response,
                          const SchedulerInput &feedback,
                          const MemCtrlInput &mem_ctrl_input)
{

    // 1. 保存时钟沿之前的输入和组合输出
    const SchedulerInput input = makeSchedulerInput(feedback);
    const SchedulerOutput output = scheduler.evaluate(input);
    const SauMemoryResponse sampled_response = response;
    const MemCtrlInput sampled_mem_ctrl = mem_ctrl_input;

    // 2. 更新各个硬件模块的内部寄存器
    clockCsr(request, output.flow_end_o);
    scheduler.clock(input);
    clockMemCtrl(output.core_state_o, sampled_mem_ctrl, sampled_response);

    // 3. 记录本次采样的 SRAM 响应
    clockMemory(sampled_response);
}

// 6.7.3 + 6.8：正常的原子时钟入口；先求值，后统一更新。
void TimingSau::clockLinkedTick(const SauRequest &request,
                                const SauMemoryResponse &response,
                                const SchedulerInput &feedback,
                                const MemCtrlInput &writeback,
                                const RfFeederPort *feeder_port_override)
{
    clockLinkedImpl(request, response, feedback, writeback, feeder_port_override, false);
}

void TimingSau::clockFeederTick(const SauRequest &request,
                                const SauMemoryResponse &response,
                                const SchedulerInput &feedback,
                                const MemCtrlInput &writeback)
{
    clockLinkedImpl(request, response, feedback, writeback, nullptr, true);
}

// 完整时序路径。先采样各模块的输出，再推进同一个上升沿。
void TimingSau::clockGemmTick(const SauRequest &request, const SauMemoryResponse &response)
{
    const bool start = current.start_reg;
    const auto &command = current.active_cmd;
    const OperationConfig operation(command[3]);
    const bool pointwise = operation.isPointwise();
    const bool wide_output = operation.wide_output;
    const bool retain_accumulators = operation.retainsAccumulators();
    const unsigned array_kernel =
        (operation.isConvolution() || pointwise) ? operation.kernel_size : 0;
    const unsigned array_instructions =
        operation.arrayInstructionCount(field(command[4], 56, 6), experimental_modes);
    const unsigned writes_per_instruction =
        operation.isDepthwiseRegister() ? (wide_output ? 2 : 1) : (wide_output ? 64 : 32);
    const unsigned expected_writes = writes_per_instruction * array_instructions;

    if (start) {
        validateLaunch(command, operation, experimental_modes);
        if (sa_feeder_model.hasRetained() &&
            !sa_feeder_model.canContinue(array_kernel, operation.register_mode,
                                         operation.transpose_mode, wide_output))
            throw std::invalid_argument("clockGemmTick: incompatible retained state");
        if (current.pending_valid || write_requests != write_responses)
            throw std::logic_error("clockGemmTick: outstanding writeback");
    }

    // 采样沿前的数据通路和 SRAM 请求。
    auto feeder_output = feeder_model.evaluate();
    if (experimental_modes && operation.transpose_mode == TransposeB) {
        std::swap(feeder_output.data_A_o, feeder_output.data_B_o);
        std::swap(feeder_output.data_A_valid_o, feeder_output.data_B_valid_o);
        std::swap(feeder_output.data_A_last_o, feeder_output.data_B_last_o);
        feeder_output.input_switch_o ^= 3U;
    }
    const auto array_feeder_output = sa_feeder_model.evaluate();
    const auto resource_before = sa_feeder_model.resourceState();
    const auto writeback_output = rf_out_model.evaluate();
    const auto unload_address_output = unload_addr.evaluate();
    const auto &scheduler_state = scheduler.schedulerState();
    const auto core_state = scheduler_state.cur_state;
    const bool old_last_ins_flag = scheduler_state.last_ins_flag_o;
    const auto sram_request = evaluateMemory().request;
    const bool sram_write = sram_request.valid && sram_request.isWrite();
    const bool final_write_request = mem_ctrl.sram_wr_last;
    const bool expected_ack = write_ack_pipe.back();
    const bool final_ack_expected = last_ack_pipe.back();
    const auto token = mem_ctrl.token_pipe.back();
    const bool expected_read =
        token.compact ? (token.valid && !token.zero)
                      : (mem_ctrl.sram_rddata_valid_reg.back() && !mem_ctrl.pw_zero_pipe.back());
    if (expected_ack && expected_read)
        throw std::logic_error(
            "clockGemmTick: overlapping expected read and write response");
    if (expected_ack && !response.valid)
        throw std::runtime_error("clockGemmTick: missing fixed-latency write ACK");
    if (expected_read && !response.valid)
        throw std::runtime_error("clockGemmTick: missing fixed-latency read response");
    if (response.valid && !expected_ack && !expected_read)
        throw std::runtime_error("clockGemmTick: unexpected SRAM response");
    if (sram_write && (retain_accumulators || write_requests >= expected_writes ||
                       final_write_request != (write_requests == expected_writes - 1)))
        throw std::logic_error("clockGemmTick: wrong write request count/last");
    // 接回阵列完成信号和 SRAM 写回完成信号。
    SchedulerInput feedback{};
    feedback.execute_finished = array_feeder_output.execute_finished;
    feedback.update_finished = array_feeder_output.update_finished;
    // RTL SA_CORE 将 register_file_out.sram_wr_last_o 直连至
    // scheduler.write_finished。此处采样时钟沿前的 RF 完成脉冲和
    // 同一个时钟沿上的 SRAM 响应，省去等待 ACK 计数寄存器更新的一拍。
    // 所有写请求仍须发出并收到 ACK。
    // 若有 ACK 缺失，上方的检查会抛出异常。
    const bool ack_now = expected_ack && response.valid;
    const bool complete_rf = rf_write_done || writeback_output.writeFinished;
    const bool complete_ack = final_write_ack || (ack_now && final_ack_expected);
    // Both flags persist until the next start. Only the transition to
    // completion is the register_file_out.sram_wr_last_o pulse.
    const bool already_complete = rf_write_done && final_write_ack;
    feedback.write_finished = !already_complete && complete_rf && complete_ack &&
                              write_requests == expected_writes &&
                              write_responses + unsigned(ack_now) == expected_writes;
    MemCtrlInput writeback_input{};
    writeback_input.sram_wr_enable = writeback_input.register_wraddr_valid =
        writeback_output.valid;
    writeback_input.register_wraddr = writeback_output.address;
    writeback_input.core_register_data_in = writeback_output.data;
    writeback_input.core_register_data_in_last = writeback_output.last;
    RegisterFileOutInput output_register_input{};
    output_register_input.coreState = core_state;
    output_register_input.resultBytes = array_feeder_output.result;
    output_register_input.resultValid = array_feeder_output.valid;
    output_register_input.resultWideBytes = array_feeder_output.wide_result;
    output_register_input.shiftFlag = wide_output;
    const RfTraversal output_rf = outputRfTraversal(command[5]);
    output_register_input.step = {
        uint8_t(output_rf.x_step), uint8_t(output_rf.y_step),
        uint8_t(output_rf.flow_step), uint8_t(output_rf.instruction_step)};
    output_register_input.burst = {
        uint8_t(output_rf.x_burst), uint8_t(output_rf.y_burst),
        uint8_t(output_rf.flow_burst), uint8_t(output_rf.instruction_burst)};
    output_register_input.unload = {unload_address_output.register_wrptr_o,
                                    unload_address_output.register_rdaddr_o,
                                    unload_address_output.register_rdaddr_valid_o,
                                    unload_address_output.register_rdaddr_last_o};
    const WritebackConfig writeback(command[5], command[6]);
    RegisterAddrInput unload_address_input{};
    unload_address_input.load_ins_valid_i = rf_out_model.unloadStart();
    unload_address_input.pw_mode_i = pointwise;
    unload_address_input.pw_plane_bytes_i = pointwisePlaneBytes(command[2]);
    unload_address_input.register_base_addr_i = writeback.address;
    unload_address_input.register_x_burst_i = writeback.x_burst;
    unload_address_input.register_y_step_i = writeback.y_step;
    unload_address_input.register_y_cycle_i = writeback.y_cycles;
    unload_address_input.register_c_step_i = writeback.channel_step;
    unload_address_input.register_c_cycle_i = writeback.channels;

    // 输入采样完成，更新各模块及写响应延迟链。
    clockLinkedImpl(request, response, feedback, writeback_input, nullptr, true);
    if (start) {
        rf_out_model.reset();
        unload_addr.reset();
        write_ack_pipe = {};
        last_ack_pipe = {};
        final_write_ack = rf_write_done = false;
        write_requests = write_responses = 0;
        refill_started_target = 0;
        boundary_refill_target = 0;
        boundary_refill_started = false;
    }
    else {
        rf_out_model.clock(output_register_input);
        unload_addr.clock(unload_address_input);
        rf_write_done |= writeback_output.writeFinished;
        if (expected_ack) {
            ++write_responses;
            final_write_ack |= final_ack_expected;
        }
        if (sram_write)
            ++write_requests;
        for (unsigned stage = 2; stage > 0; --stage) {
            write_ack_pipe[stage] = write_ack_pipe[stage - 1];
            last_ack_pipe[stage] = last_ack_pipe[stage - 1];
        }
        write_ack_pipe[0] = sram_write;
        last_ack_pipe[0] = sram_write && final_write_request;
    }
    const bool refill_in_progress =
        (resource_before.refillHold &&
         resource_before.loaded < resource_before.refillTarget &&
         refill_started_target == resource_before.refillTarget) ||
        (boundary_refill_started && resource_before.loaded < boundary_refill_target);
    sa_feeder_model.clock(
        feeder_output, start, operation.shift_amount, operation.flow_mode == 1,
        operation.flow_count, array_kernel, operation.hasBias(), retain_accumulators,
        operation.register_mode, operation.transpose_mode, array_instructions,
        operation.reuse_mode, wide_output, old_last_ins_flag, experimental_modes,
        refill_in_progress,
        operation.reuse_mode == NoReuse && array_kernel == 0 &&
            VerticalLoadConfig(command[4]).y_cycles == 1);
}

void TimingSau::clockLinkedImpl(const SauRequest &request,
                                const SauMemoryResponse &response,
                                const SchedulerInput &feedback,
                                const MemCtrlInput &writeback,
                                const RfFeederPort *feeder_port_override,
                                bool use_feeder_model)
{
    const RegisterAddrInput register_address_input = makeRegisterAddrInput();
    const RegisterAddrOutput register_address_output = register_addr.evaluate();
    SchedulerInput scheduler_input = makeSchedulerInput(feedback);
    const auto register_file_output = register_file_in.evaluate();
    // 参见 SA_CORE.sv 192–196 行。最后一笔 RF 写入完成后，Compact 加载才结束。
    scheduler_input.register_load_done_flag =
        register_address_input.compact_mode_i
            ? register_file_output.compact_rf_load_done_o
            : register_address_output.register_rdaddr_last_o;
    scheduler_input.reuse_load_done_flag =
        register_file_output.data_last_o; // RTL 的 Last 信号未加门控。

    const auto previous_feeder_output = feeder_model.evaluate();
    if (use_feeder_model)
        scheduler_input.last_flow_time_clear_i =
            previous_feeder_output.last_flow_time_clear_o;

    // MemAddr 只需要 Scheduler 的寄存器输出，不依赖其 flow_end 组合输出。
    const SchedulerOutput previous_scheduler_output = scheduler.evaluate(scheduler_input);
    MemAddrInput memory_address_input =
        makeMemAddrInput(previous_scheduler_output, register_address_output);
    memory_address_input.load_start_flag |= register_address_input.compact_mode_i &&
                                            register_file_output.compact_rf_load_done_o;
    const RfFeederPort feeder_ports =
        use_feeder_model ? RfFeederPort{previous_feeder_output.register_file_wvalid_o,
                                   previous_feeder_output.register_file_wdata_o,
                                   previous_feeder_output.register_file_rden_o}
                    : (feeder_port_override ? *feeder_port_override : rf_write_bridge);
    auto register_file_input = makeRegisterFileInInput(
        previous_scheduler_output, register_address_output, feeder_ports);
    const auto array_resources = sa_feeder_model.resourceState();
    if (use_feeder_model && experimental_modes && array_resources.refillHold) {
        register_file_input.data_rden_i = false;
        memory_address_input.hold_flow_start = true;
        // 上一个结果帧退出的同一时钟沿可接受 RF 读请求。
        // RF 到 Feeder 的延迟使新数据不会在释放当拍到达 T1，
        // 因此无需等到下一拍的所有权状态。
        const auto previous_array_result = sa_feeder_model.evaluate();
        const bool bank_released =
            array_resources.completed >= array_resources.priorOutputTarget &&
            array_resources.highBank < 0;
        const bool bank_retires_this_edge =
            array_resources.completed + 1 == array_resources.priorOutputTarget &&
            array_resources.highBank == 1 && previous_array_result.valid &&
            previous_array_result.last;
        // T1 负责高字节输出时，T0 仍可接收新帧。
        // 以沿前实际的就绪状态和所有权为准，避免按帧序号奇偶性推测。
        const bool t0_free = array_resources.loaded % 32 == 0 &&
                             array_resources.frameTag[0] < 0 && array_resources.ready0;
        if (refill_started_target != array_resources.refillTarget &&
            array_resources.loaded < array_resources.refillTarget &&
            array_resources.consumed >= array_resources.firstComputeTarget &&
            (bank_released || bank_retires_this_edge || t0_free) &&
            register_file_in.registerFileInState().state ==
                RegisterFileIn::ReadState::IDLE) {
            register_file_input.force_refill = true;
            refill_started_target = array_resources.refillTarget;
        }
    }
    else
        refill_started_target = 0;
    // 候选方案会在 T0 仍被占用时推迟指令间预取。
    // 高字节结果固定从 T1 输出，须保证 T1 可用，且不迁移数据。
    if (use_feeder_model && experimental_modes && array_resources.tracked &&
        array_resources.active && !array_resources.refillHold &&
        register_file_input.reuse_mode_i != 2) {
        const auto &register_file_state = register_file_in.registerFileInState();
        const unsigned flow_count = OperationConfig(current.active_cmd[3]).flow_count;
        if (boundary_refill_target && array_resources.loaded >= boundary_refill_target) {
            boundary_refill_target = 0;
            boundary_refill_started = false;
        }
        if (!boundary_refill_target &&
            register_file_state.state == RegisterFileIn::ReadState::IDLE &&
            register_file_state.cnt_ins && register_file_state.cnt_flow == 0 &&
            register_file_input.data_rden_i && array_resources.frameTag[0] >= 0) {
            boundary_refill_target =
                (unsigned(register_file_state.cnt_ins) * flow_count + 1) * 32;
        }
        if (boundary_refill_target) {
            register_file_input.data_rden_i = false;
            if (!boundary_refill_started &&
                register_file_state.state == RegisterFileIn::ReadState::IDLE &&
                array_resources.loaded >= boundary_refill_target - 32 &&
                array_resources.frameTag[0] < 0 && array_resources.ready0) {
                register_file_input.force_refill = true;
                boundary_refill_started = true;
            }
        }
    }

    if (use_feeder_model) {
        register_file_input.data_zero_i = previous_feeder_output.register_file_wzero_o;
        register_file_input.data_first_i = previous_feeder_output.register_file_wfirst_o;
        register_file_input.data_token_last_i =
            previous_feeder_output.register_file_wlast_o;
        register_file_input.data_compact_i =
            previous_feeder_output.register_file_wcompact_o;
        register_file_input.data_compact_ptr_i =
            previous_feeder_output.register_file_wwrptr_o;
    }
    // 采样 MemCtrl 在时钟沿前的输出。
    const auto previous_memory_read = evaluateReadData();
    FeederInput feeder_input{};
    if (use_feeder_model) {
        const auto &visible_cmd = visibleCommand(current);
        const OperationConfig operation(visible_cmd[3]);
        feeder_input.EN_i = previous_memory_read.core_register_data_out_valid;
        feeder_input.data_last_i = previous_memory_read.core_register_data_out_last;
        feeder_input.data_i = previous_memory_read.core_register_data_out.readData;
        feeder_input.register_zero_i = previous_memory_read.token.zero;
        feeder_input.register_first_i = previous_memory_read.token.first;
        feeder_input.register_token_last_i = previous_memory_read.token.last;
        feeder_input.register_compact_i = previous_memory_read.token.compact;
        feeder_input.register_compact_wrptr_i = previous_memory_read.token.wrptr;
        feeder_input.ins_valid_i = current.start_reg;
        feeder_input.conv_kernal_i = operation.kernel_size;
        feeder_input.pw_mode_i = operation.isPointwise();
        feeder_input.reuse_mode_i = operation.reuse_mode;
        feeder_input.register_mode_i = operation.register_mode;
        feeder_input.pe_work_mode_i = operation.pe_work_mode;
        feeder_input.trans_mode_i = operation.scheduledTranspose(experimental_modes, visible_cmd[4]);
        feeder_input.flow_times_i = operation.flow_count;
        feeder_input.stride_flag_i = operation.stride == 2;
        feeder_input.shift_flag_i = operation.wide_output;
        feeder_input.last_ins_flag_i = previous_scheduler_output.last_ins_flag_o;
        feeder_input.core_state_i = previous_scheduler_output.core_state_o;
        feeder_input.input_switch_i = previous_scheduler_output.input_switch_o;
        feeder_input.last_ins_time_i = previous_scheduler_output.last_ins_time_o;
        feeder_input.last_flow_time_i = previous_scheduler_output.last_flow_time_o;
        feeder_input.register_file_output = register_file_output;
    }
    RfFeederPort next_write_bridge{};
    next_write_bridge.register_file_wvalid_o =
        previous_memory_read.core_register_data_out_valid;
    next_write_bridge.register_file_wdata_o =
        previous_memory_read.core_register_data_out.readData;
    const MemAddrOutput memory_address_output = mem_addr.evaluate(memory_address_input);
    scheduler_input.load_done_flag = memory_address_output.load_done_flag;
    // 使用真实 Done 后重新求值，禁止用临时的 feedback 决定 flow_end。
    const SchedulerOutput scheduler_output = scheduler.evaluate(scheduler_input);

    MemCtrlInput mem_ctrl_input = writeback;
    mem_ctrl_input.register_rdaddr = register_address_output.register_rdaddr_o;
    mem_ctrl_input.register_rdaddr_valid = register_address_output.register_rdaddr_valid_o;
    mem_ctrl_input.register_rdaddr_last = register_address_output.register_rdaddr_last_o;
    mem_ctrl_input.sram_mem_addr = memory_address_output.sram_mem_addr;
    mem_ctrl_input.sram_rd_enable = memory_address_output.sram_rd_enable;
    mem_ctrl_input.sram_rdaddr_last = memory_address_output.sram_rdaddr_last;
    mem_ctrl_input.pw_zero_token_i = memory_address_output.pw_zero_token_o;
    mem_ctrl_input.token = {register_address_output.register_token_valid_o,
                            register_address_output.register_zero_flag_o,
                            register_address_output.register_first_token_o,
                            register_address_output.register_token_last_o,
                            register_address_output.register_compact_mode_o,
                            register_address_output.register_compact_wrptr_o};

    // 全部输入和输出已经采样，以下调用共同模拟同一个上升沿。
    register_addr.clock(register_address_input);
    mem_addr.clock(memory_address_input);
    register_file_in.clock(register_file_input);
    if (use_feeder_model)
        feeder_model.clock(feeder_input);
    rf_write_bridge = next_write_bridge;
    clockCsr(request, scheduler_output.flow_end_o);
    scheduler.clock(scheduler_input);
    clockMemCtrl(scheduler_output.core_state_o, mem_ctrl_input, response);
    clockMemory(response);
}

// 6.5 阶段联调入口：保留旧入口，避免影响之前的人工反馈测试
void TimingSau::clockTick(const SauRequest &request, const SauMemoryResponse &response,
                          const SchedulerInput &feedback,
                          const MemCtrlInput &mem_ctrl_input,
                          const RegisterAddrInput &register_addr_input)
{

    // 1. 采样沿前 CSR 和 RegisterAddr 输出
    RegisterAddrInput address_input = register_addr_input;
    address_input.load_ins_valid_i = current.start_reg;
    const RegisterAddrOutput address_output = register_addr.evaluate();

    // 2. 连接地址、Valid 与 Last（普通模式）
    SchedulerInput linked_feedback = feedback;
    linked_feedback.register_load_done_flag = address_output.register_rdaddr_last_o;

    MemCtrlInput linked_mem = mem_ctrl_input;
    linked_mem.register_rdaddr = address_output.register_rdaddr_o;
    linked_mem.register_rdaddr_valid = address_output.register_rdaddr_valid_o;
    linked_mem.register_rdaddr_last = address_output.register_rdaddr_last_o;
    linked_mem.token = {
        address_output.register_token_valid_o,  address_output.register_zero_flag_o,
        address_output.register_first_token_o,  address_output.register_token_last_o,
        address_output.register_compact_mode_o, address_output.register_compact_wrptr_o};

    // 3. 推进同一个时钟沿；旧输出已保存，不会提前一拍
    register_addr.clock(address_input);
    clockTick(request, response, linked_feedback, linked_mem);
}

namespace
{

// 每种模式按运算方式、取数与 RF 布局、写回形状检查启动配置。
struct LaunchConfig
{
    LaunchConfig(const CommandRegisters &command, const OperationConfig &operation,
                 bool experimental_modes)
        : mode(operation), horizontal(command[1]), input_rf(inputRfTraversal(command[2])),
          vertical(command[4]), output_rf(outputRfTraversal(command[5])),
          writeback(command[5], command[6]),
          input_rf_reserved_zero(field(command[2], 28, 4) == 0 &&
                                 field(command[2], 60, 4) == 0),
          pointwise_plane_bytes(pointwisePlaneBytes(command[2])),
          pointwise_weight_stride(pointwiseWeightStrideBytes(command[4])),
          experimental(experimental_modes)
    {}

    const OperationConfig &mode;
    HorizontalLoadConfig horizontal;
    RfTraversal input_rf;
    VerticalLoadConfig vertical;
    RfTraversal output_rf;
    WritebackConfig writeback;
    bool input_rf_reserved_zero;
    uint32_t pointwise_plane_bytes, pointwise_weight_stride;
    bool experimental;

    bool supportsPointwise() const;
    bool supportsConvolution() const;
    bool supportsNativeDepthwise() const;
    bool supportsNativeConvolution() const;
    bool supportsAReuseGemm() const;
    bool supportsBReuseGemm() const;
    bool supportsMultiInstructionAbdt() const;
    bool supportsOrdinaryGemm() const;

    bool hasTransposedGemmWeights(unsigned min_y_step) const;
    bool hasColumnTiledGemmWriteback() const;
};

bool LaunchConfig::supportsPointwise() const
{
    const unsigned channels = horizontal.channels;
    const unsigned width_blocks = horizontal.pointwise_width_blocks;
    const bool valid_operation =
        mode.isPointwise() && mode.reuse_mode == ReuseA && mode.transpose_mode == NoTranspose &&
        (mode.flow_mode == 1 || (mode.flow_mode == 2 && !mode.hasBias())) &&
        mode.stride == 1 && (!mode.wide_output || (experimental && channels % 2 == 0)) &&
        mode.rf_offset == 0 && isSramAligned(mode.bias_address) && mode.flow_count == 1;

    const bool valid_activation =
        channels >= 1 && channels <= 32 && width_blocks >= 1 && width_blocks <= 256 &&
        width_blocks * channels <= 256 && horizontal.pointwise_spatial_block < width_blocks &&
        horizontal.pad == 0 && pointwise_plane_bytes >= width_blocks * Sram256Bytes &&
        isSramAligned(pointwise_plane_bytes) && horizontal.x_burst == 1 &&
        horizontal.y_cycles == 1;
    const bool valid_input_rf =
        input_rf.x_burst == 1 && input_rf.y_burst == 32 && input_rf.flow_burst == 1 &&
        input_rf.instruction_burst == 1;
    const bool valid_weights =
        pointwise_weight_stride >= Sram256Bytes && isSramAligned(pointwise_weight_stride) &&
        vertical.x_burst == 1 && vertical.y_cycles == 32 && vertical.flow_cycles == 1 &&
        vertical.instructions == 1;

    return valid_operation && valid_activation && valid_input_rf && valid_weights &&
           output_rf.x_step == 0 && output_rf.y_step == 1 && output_rf.flow_step == 0 &&
           output_rf.instruction_step == 0 && output_rf.x_burst == 1 &&
           output_rf.y_burst == 32 && output_rf.flow_burst == 1 &&
           output_rf.instruction_burst == 1 && writeback.channels == 32 &&
           writeback.x_burst == (mode.wide_output ? 2U : 1U) && writeback.y_cycles == 1;
}

// 单行卷积输出。Compact 按窗口取数，其余模式按整行取数。
bool LaunchConfig::supportsConvolution() const
{
    const unsigned kernel = mode.kernel_size;
    const unsigned taps = kernel * kernel;
    const unsigned stride = mode.stride;
    const unsigned flows = mode.flow_count;
    const unsigned instructions = vertical.instructions;
    const unsigned pad = horizontal.pad;
    const bool compact = mode.isCompact();
    const bool depthwise = mode.isDepthwiseRegister();
    const bool wide = mode.wide_output;
    const bool retain = mode.retainsAccumulators();
    const bool valid_depthwise =
        depthwise && !retain && flows == (wide ? 2U : 1U) &&
        (instructions == 1 || (experimental && wide));
    const bool valid_operation =
        mode.isConvolution() && mode.transpose_mode == NoTranspose && mode.reuse_mode == ReuseA &&
        (mode.usesFullArray() || compact || valid_depthwise) &&
        (mode.flow_mode == 1 || mode.flow_mode == 2) &&
        (!wide || (experimental && instructions <= 4 && flows % 2 == 0)) &&
        mode.hasBias() && isSramAligned(mode.bias_address) && flows >= 1 && flows * taps <= 2047;

    if (!valid_operation)
        return false;

    const unsigned compact_blocks = (31 * stride + kernel + 31) / 32;
    const unsigned load_blocks = compact ? compact_blocks : horizontal.x_burst;
    const unsigned blocks_per_channel = load_blocks * horizontal.y_cycles;
    const bool valid_window =
        compact ? mode.rf_offset == 32 - pad && pad == (kernel - 1) / 2 &&
                      instructions == 1 && horizontal.x_burst == compact_blocks + 1 &&
                      horizontal.y_step == horizontal.x_end + 1 &&
                      horizontal.x_start <= horizontal.x_end + 1
                : mode.rf_offset == 0 && instructions >= 1 && instructions <= 8 &&
                      (!retain || instructions == 1) &&
                      horizontal.x_burst == stride * instructions + 1 &&
                      horizontal.y_step == stride * instructions + (pad == 0);
    const bool valid_padding =
        pad == 0 || (pad == (kernel - 1) / 2 && horizontal.validYRange(kernel) &&
                     (compact || (horizontal.x_start == 0 &&
                                  horizontal.x_end == stride * instructions - 1)));
    const bool valid_activation =
        valid_window && valid_padding && horizontal.channels == flows &&
        blocks_per_channel * horizontal.channels <= 256 &&
        horizontal.y_cycles == kernel && horizontal.channel_step >= kernel;

    const bool valid_input_rf =
        input_rf.x_step == 1 && input_rf.x_burst == (compact ? compact_blocks : stride + 1) &&
        input_rf.y_step == load_blocks && input_rf.y_burst == kernel &&
        input_rf.flow_step == blocks_per_channel && input_rf.flow_burst == flows &&
        input_rf.instruction_burst == instructions &&
        (!compact || input_rf.instruction_step == 0) &&
        (instructions == 1 || input_rf.instruction_step == stride);
    const bool valid_weights =
        vertical.x_burst == 1 && vertical.y_cycles == taps && vertical.y_step > 0 &&
        vertical.flow_step == taps && vertical.flow_cycles == flows &&
        vertical.instruction_step == 0;

    return valid_activation && valid_input_rf && valid_weights &&
           output_rf.x_step == 0 && output_rf.y_step == instructions &&
           output_rf.x_burst == 1 && output_rf.y_burst == 32 && output_rf.flow_burst == 1 &&
           output_rf.instruction_burst == instructions && writeback.channels == (depthwise ? 1 : 32) &&
           writeback.x_burst == (wide ? 2U : 1U) * instructions && writeback.y_cycles == 1 &&
           writeback.y_step > 0 && writeback.channel_step > 0;
}

// DW2d.hpp 先加载完整输入行，再执行最多八条空间指令。
bool LaunchConfig::supportsNativeDepthwise() const
{
    const unsigned kernel = mode.kernel_size;
    const unsigned taps = kernel * kernel;
    const unsigned stride = mode.stride;
    const unsigned input_blocks = horizontal.y_step;
    const unsigned instructions = vertical.instructions;
    const bool valid_operation =
        mode.isConvolution() && mode.isDepthwiseRegister() && mode.reuse_mode == ReuseA &&
        mode.transpose_mode == NoTranspose && mode.flow_mode == 1 && !mode.wide_output &&
        mode.flow_count == 1 && mode.hasBias() && isSramAligned(mode.bias_address) &&
        instructions >= 1 && instructions <= 8;
    if (!valid_operation)
        return false;

    const bool valid_activation =
        horizontal.channels == 1 && input_blocks >= 1 && input_blocks <= 62 &&
        horizontal.x_burst == input_blocks + (horizontal.pad != 0) &&
        horizontal.y_cycles == kernel && horizontal.x_burst * kernel + stride < 256 &&
        horizontal.pad <= kernel / 2 && horizontal.channel_step >= 1 &&
        (horizontal.pad == 0 || (horizontal.x_start == 0 && horizontal.x_end == input_blocks - 1 &&
                                 horizontal.validYRange(kernel))) &&
        mode.rf_offset + (instructions - 1) * stride < input_blocks;
    const bool valid_input_rf =
        input_rf_reserved_zero && input_rf.x_step == 1 && input_rf.x_burst == stride + 1 &&
        input_rf.y_step == horizontal.x_burst && input_rf.y_burst == kernel &&
        input_rf.flow_step == 0 && input_rf.flow_burst == 1 &&
        input_rf.instruction_step == stride && input_rf.instruction_burst == instructions;
    const bool valid_weights =
        vertical.reserved_zero && vertical.x_step == 0 && vertical.x_burst == 1 &&
        vertical.y_step == 1 && vertical.y_cycles == taps && vertical.flow_step == 0 &&
        vertical.flow_cycles == 1 && vertical.instruction_step == 0;

    return valid_activation && valid_input_rf && valid_weights &&
           output_rf.x_step == 0 && output_rf.y_step == instructions &&
           output_rf.flow_step == 1 && output_rf.instruction_step == 1 &&
           output_rf.x_burst == 1 && output_rf.y_burst == 32 && output_rf.flow_burst == 1 &&
           output_rf.instruction_burst == instructions && writeback.channels == 1 &&
           writeback.x_burst == instructions && writeback.y_cycles == 1 &&
           writeback.y_step >= instructions && writeback.channel_step > 0;
}

// conv_height_only_compact_window_v2.hpp 的整行路径保留物理行距，
// 因此最后一个输出块不满时，物理行距仍可能大于指令覆盖的范围。
bool LaunchConfig::supportsNativeConvolution() const
{
    const unsigned kernel = mode.kernel_size;
    const unsigned taps = kernel * kernel;
    const unsigned stride = mode.stride;
    const unsigned flows = mode.flow_count;
    const unsigned instructions = vertical.instructions;
    const unsigned pitch = horizontal.y_step;
    const unsigned pad = horizontal.pad;
    const bool compact = mode.isCompact();
    const bool valid_operation =
        mode.isConvolution() && mode.transpose_mode == NoTranspose && mode.reuse_mode == ReuseA &&
        (mode.usesFullArray() || compact) && (mode.flow_mode == 1 || mode.flow_mode == 2) &&
        !mode.wide_output && mode.hasBias() && isSramAligned(mode.bias_address) &&
        flows >= 1 && flows * taps <= 2047;
    if (!valid_operation)
        return false;

    const unsigned compact_blocks = (31 * stride + kernel + 31) / 32;
    const unsigned load_blocks = compact ? compact_blocks : horizontal.x_burst;
    const bool valid_window =
        compact ? horizontal.x_burst == compact_blocks + 1 && horizontal.x_start <= pitch &&
                      instructions == 1 && mode.rf_offset == 32 - pad
                : pitch <= 62 && horizontal.x_burst == pitch + 1 && horizontal.x_start == 0 &&
                      mode.rf_offset == 0 && instructions == (pitch + stride - 1) / stride &&
                      instructions <= 8 && (!mode.retainsAccumulators() || instructions == 1);
    const bool valid_activation =
        valid_window && pad == kernel / 2 && pitch >= 1 && pitch <= 64 &&
        horizontal.channel_step >= 1 && horizontal.channels == flows &&
        horizontal.y_cycles == kernel && horizontal.validYRange(kernel) &&
        horizontal.x_end + 1 == pitch && load_blocks * horizontal.y_cycles * horizontal.channels <= 256;
    const bool valid_input_rf =
        input_rf_reserved_zero && input_rf.x_step == 1 &&
        input_rf.x_burst == (compact ? compact_blocks : stride + 1) &&
        input_rf.y_step == load_blocks && input_rf.y_burst == kernel &&
        input_rf.flow_step == load_blocks * kernel && input_rf.flow_burst == flows &&
        input_rf.instruction_step == (compact ? 0 : stride) &&
        input_rf.instruction_burst == instructions;
    const bool valid_weights =
        vertical.reserved_zero && vertical.x_step == 0 && vertical.x_burst == 1 &&
        vertical.y_step > 0 && vertical.y_cycles == taps && vertical.flow_step == taps &&
        vertical.flow_cycles == flows && vertical.instruction_step == 0;

    return valid_activation && valid_input_rf && valid_weights &&
           output_rf.x_step == 0 && output_rf.y_step == instructions &&
           output_rf.flow_step == 1 && output_rf.instruction_step == 1 &&
           output_rf.x_burst == 1 && output_rf.y_burst == 32 && output_rf.flow_burst == 1 &&
           output_rf.instruction_burst == instructions && writeback.channels == 32 &&
           writeback.x_burst == instructions && writeback.y_cycles == 1 &&
           writeback.y_step >= instructions && writeback.channel_step > 0;
}

bool LaunchConfig::hasTransposedGemmWeights(unsigned min_y_step) const
{
    return vertical.reserved_zero && vertical.x_step == 0 && vertical.x_burst == 1 &&
           vertical.y_step >= min_y_step && vertical.y_cycles == 32 &&
           vertical.flow_step == 32 && vertical.flow_cycles == mode.flow_count &&
           vertical.instruction_step == 1;
}

bool LaunchConfig::hasColumnTiledGemmWriteback() const
{
    const unsigned instructions = vertical.instructions;
    return output_rf.x_step == 0 && output_rf.y_step == instructions &&
           output_rf.flow_step == 1 && output_rf.instruction_step == 1 &&
           output_rf.x_burst == 1 && output_rf.y_burst == 32 && output_rf.flow_burst == 1 &&
           output_rf.instruction_burst == instructions && writeback.channels == 1 &&
           writeback.x_burst == (mode.wide_output ? 2U : 1U) * instructions &&
           writeback.y_cycles == 32 && writeback.y_step >= writeback.x_burst &&
           writeback.channel_step == 1;
}

// matmul_n32_v2.hpp 复用一个 A tile，B 按输出列块连续存放。
bool LaunchConfig::supportsAReuseGemm() const
{
    const unsigned flows = mode.flow_count;
    const unsigned instructions = vertical.instructions;
    const bool transposes_a = mode.transpose_mode == TransposeA && mode.usesFullArray();
    const bool transposes_b = mode.transpose_mode == TransposeB && mode.register_mode == 0;
    const bool valid_transpose =
        (transposes_a && !mode.wide_output) ||
        (transposes_b && !mode.wide_output && instructions == 1 && flows == 1) ||
        (experimental && (transposes_a || transposes_b) && (!mode.wide_output || instructions <= 4));
    // In the 32x32 single-flow ATBD probes, Yinglong's PE modes
    // 2/3 still select the MAC. Do not generalize to other layouts.
    const bool reuse_mac =
        (mode.pe_work_mode == 2 || mode.pe_work_mode == 3) &&
        transposes_a && mode.register_mode == 0 && mode.flow_mode == 0 &&
        !mode.wide_output && flows == 1 && instructions == 1;
    const bool valid_operation =
        (mode.pe_work_mode == 0 || reuse_mac) && mode.reuse_mode == ReuseA && valid_transpose &&
        mode.kernel_size == 0 && mode.stride == 1 && mode.rf_offset == 0 && !mode.hasBias() &&
        flows >= 1 && flows <= 8 && instructions >= 1 && instructions <= 8 &&
        (!mode.retainsAccumulators() || instructions == 1);

    const bool valid_activation =
        horizontal.channels == 1 && horizontal.x_burst == flows &&
        horizontal.y_cycles == 32 && horizontal.y_step >= flows && horizontal.pad == 0;
    const bool valid_input_rf =
        input_rf_reserved_zero && input_rf.x_step == 0 && input_rf.x_burst == 1 &&
        input_rf.y_step == flows && input_rf.y_burst == 32 && input_rf.flow_step == 1 &&
        input_rf.flow_burst == flows && input_rf.instruction_step == 0 &&
        input_rf.instruction_burst == instructions;

    return valid_operation && valid_activation && valid_input_rf &&
           hasTransposedGemmWeights(1) && hasColumnTiledGemmWriteback();
}

bool LaunchConfig::supportsBReuseGemm() const
{
    const unsigned flows = mode.flow_count;
    const unsigned instructions = vertical.instructions;
    const bool valid_operation =
        mode.pe_work_mode == 0 && mode.reuse_mode == ReuseB && mode.transpose_mode == TransposeA &&
        mode.usesFullArray() && mode.kernel_size == 0 && mode.stride == 1 &&
        (!mode.wide_output || (experimental && instructions <= 4)) &&
        mode.rf_offset == 0 && !mode.hasBias() && flows >= 1 && flows <= 8 &&
        instructions >= 1 && instructions <= 8 && (!mode.retainsAccumulators() || instructions == 1);
    const bool valid_activation =
        horizontal.channels == flows && horizontal.x_burst == 1 && horizontal.y_cycles == 32 &&
        horizontal.y_step >= 1 && horizontal.channel_step >= 32 && horizontal.pad == 0;
    const bool valid_input_rf =
        input_rf_reserved_zero && input_rf.x_step == 0 && input_rf.x_burst == 1 &&
        input_rf.y_step == 1 && input_rf.y_burst == 32 && input_rf.flow_step == 32 &&
        input_rf.flow_burst == flows && input_rf.instruction_step == 0 &&
        input_rf.instruction_burst == instructions;
    const bool valid_weights =
        vertical.reserved_zero && vertical.x_step >= flows && vertical.x_burst == 32 &&
        vertical.y_step == 1 && vertical.y_cycles == 1 && vertical.flow_step == 1 &&
        vertical.flow_cycles == flows && vertical.instruction_step >= 32;

    return valid_operation && valid_activation && valid_input_rf && valid_weights &&
           output_rf.x_step == 0 && output_rf.y_step == 1 && output_rf.flow_step == 1 &&
           output_rf.instruction_step == 32 && output_rf.x_burst == 1 &&
           output_rf.y_burst == 32 && output_rf.flow_burst == 1 &&
           output_rf.instruction_burst == instructions && writeback.channels == instructions &&
           writeback.x_burst == (mode.wide_output ? 2U : 1U) && writeback.y_cycles == 32 &&
           writeback.y_step >= writeback.x_burst && writeback.channel_step >= 32;
}

// 实验性的多指令 ABDT 使用未转置的输入，B 的列块交错排列。
bool LaunchConfig::supportsMultiInstructionAbdt() const
{
    const unsigned flows = mode.flow_count;
    const unsigned instructions = vertical.instructions;
    const bool valid_operation =
        experimental && mode.transpose_mode == Abdt && mode.register_mode == 0 &&
        mode.reuse_mode == NoReuse && mode.pe_work_mode == 0 && !mode.retainsAccumulators() &&
        mode.kernel_size == 0 && mode.stride == 1 && mode.rf_offset == 0 && !mode.hasBias() &&
        flows >= 1 && flows <= 8 && instructions >= 2 &&
        instructions <= (mode.wide_output ? 4U : 8U);
    const bool valid_activation =
        horizontal.channels == 1 && horizontal.x_burst == 32 &&
        horizontal.y_cycles == flows && horizontal.pad == 0;
    const bool valid_input_rf =
        input_rf_reserved_zero && input_rf.x_step == 1 && input_rf.x_burst == 32 &&
        input_rf.y_step == 0 && input_rf.y_burst == 1 && input_rf.flow_step == 32 &&
        input_rf.flow_burst == flows && input_rf.instruction_step == 0 &&
        input_rf.instruction_burst == instructions;

    return valid_operation && valid_activation && valid_input_rf &&
           hasTransposedGemmWeights(instructions) && hasColumnTiledGemmWriteback();
}

// 普通 GEMM 使用整个阵列，输入 RF 仅读一行，输出 RF 只有 X 维递增。
bool LaunchConfig::supportsOrdinaryGemm() const
{
    const unsigned flows = mode.flow_count;
    // For a direct 8-bit ABD command the Yinglong SA_PE_array uses the MAC
    // even with op_mode 2/3. These encodings do not select a dedicated
    // transpose or addition path in this configuration.
    const bool direct_mac =
        (mode.pe_work_mode == 2 || mode.pe_work_mode == 3) &&
        mode.transpose_mode == NoTranspose && mode.register_mode == 0 &&
        mode.flow_mode == 0 && !mode.wide_output && flows == 1;
    const bool valid_transpose =
        (mode.transpose_mode == NoTranspose && mode.usesFullArray()) ||
        (mode.transpose_mode == Abdt && mode.register_mode == 0 &&
         (experimental || (!mode.wide_output && flows == 1)));
    const bool valid_operation =
        (mode.pe_work_mode == 0 || direct_mac) && mode.reuse_mode == NoReuse && valid_transpose &&
        mode.kernel_size == 0 && mode.stride == 1 && mode.rf_offset == 0 && !mode.hasBias() &&
        flows >= 1 && flows <= 8;
    const bool valid_activation =
        horizontal.pad == 0 && horizontal.channels == 1 &&
        horizontal.x_burst * horizontal.y_cycles == 32 * flows;
    const bool valid_input_rf =
        input_rf.x_step == 1 && input_rf.x_burst == 32 && input_rf.y_burst == 1 &&
        input_rf.flow_burst == flows && (flows == 1 || input_rf.flow_step == 32) &&
        input_rf.instruction_burst == 1;
    const bool valid_weights =
        vertical.x_burst * vertical.y_cycles == 32 &&
        (vertical.x_burst <= 1 || vertical.x_step != 0) &&
        (vertical.y_cycles <= 1 || vertical.y_step != 0) &&
        vertical.flow_cycles == flows && vertical.instructions == 1;

    return valid_operation && valid_activation && valid_input_rf && valid_weights &&
           output_rf.x_step == 1 && output_rf.x_burst == 32 && output_rf.y_burst == 1 &&
           output_rf.flow_burst == 1 && output_rf.instruction_burst == 1 &&
           writeback.channels == 1 &&
           writeback.x_burst * writeback.y_cycles == (mode.wide_output ? 64 : 32);
}

void validateLaunch(const CommandRegisters &command, const OperationConfig &operation,
                    bool experimental_modes)
{
    const LaunchConfig config(command, operation, experimental_modes);
    if (!isSramAligned(field(command[0], 0, 32)) ||
        !isSramAligned(field(command[0], 32, 32)) ||
        !isSramAligned(config.writeback.address))
        throw std::invalid_argument("clockGemmTick: A/B/C must be 32-byte aligned");

    if (!config.supportsMultiInstructionAbdt() && !config.supportsPointwise() &&
        !config.supportsConvolution() && !config.supportsNativeDepthwise() &&
        !config.supportsNativeConvolution() && !config.supportsAReuseGemm() &&
        !config.supportsBReuseGemm() && !config.supportsOrdinaryGemm())
        throw std::invalid_argument(
            "clockGemmTick: unsupported command: unsupported SAU mode/shape (see util/brs/yinglong_sau/README.md)");
}

} // namespace

} // namespace brs
} // namespace gem5
