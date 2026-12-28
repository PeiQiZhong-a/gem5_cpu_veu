#ifndef __BRS_SAU_FEEDER_HH__
#define __BRS_SAU_FEEDER_HH__

#include "brs/sau/shift_register.hh"

namespace gem5
{
namespace brs
{

struct FeederInput
{
    bool EN_i = false, data_last_i = false, pw_mode_i = false;
    RfBlock data_i{};

    bool register_zero_i = false, register_first_i = false;
    bool register_token_last_i = false, register_compact_i = false;
    uint8_t register_compact_wrptr_i = 0;

    uint8_t conv_kernal_i = 0, reuse_mode_i = 0, register_mode_i = 0;
    uint8_t pe_work_mode_i = 0, trans_mode_i = 0, flow_times_i = 0;
    bool stride_flag_i = false, shift_flag_i = false, ins_valid_i = false,
         last_ins_flag_i = false;

    registerfile_state_e core_state_i = registerfile_state_e::IDLE;
    uint8_t input_switch_i = 0;
    bool last_ins_time_i = false, last_flow_time_i = false;
    RegisterFileInOutput register_file_output{};
};

struct FeederOutput
{
    bool register_file_wvalid_o = false, register_file_rden_o = false;
    RfBlock register_file_wdata_o{};
    bool register_file_wzero_o = false, register_file_wfirst_o = false;
    bool register_file_wlast_o = false, register_file_wcompact_o = false;
    uint8_t register_file_wwrptr_o = 0;

    RfBlock data_A_o{}, data_B_o{};
    std::array<uint8_t, 64> data_C_o{};
    bool data_A_valid_o = false, data_A_last_o = false;
    bool data_B_valid_o = false, data_B_last_o = false, data_C_valid_o = false;

    uint8_t input_switch_o = 0;
    bool last_flow_time_o = false, last_flow_time_clear_o = false;
};

// 将 SRAM 读回和输入寄存器文件的数据组织成 A/B 操作数与 C 偏置。
class Feeder
{
  public:
    static constexpr unsigned STATE_DELAY = 7;

    struct ControlStage
    {
        registerfile_state_e core_state = registerfile_state_e::IDLE;
        uint8_t input_switch = 0;
        bool last_flow = false, last_ins = false;
    };

    void reset();
    FeederOutput evaluate() const;
    void clock(const FeederInput &input);

    const std::array<ControlStage, STATE_DELAY> &controlPipe() const
    {
        return current_state.control_pipe;
    }

  private:
    enum class OutState : uint8_t {
        NO_INPUT,
        ONE_INPUT,
        TWO_INPUT
    };

    struct Config
    {
        uint8_t kernel_size = 0, reuse_mode = 0, register_mode = 0, pe_work_mode = 0,
                transpose_mode = 0, flow_count = 0;
        bool stride_flag = false, shift_flag = false, last_instruction = false,
             convolution_reuse = false;
    };

    struct OutStage
    {
        bool data_enable = false, data_last = false, last_flow = false;
        uint8_t input_switch = 0;
    };

    struct State
    {
        Config config{};
        std::array<ControlStage, STATE_DELAY> control_pipe{};
        registerfile_state_e delayed_core_state = registerfile_state_e::IDLE;

        bool delayed_data_enable = false, delayed_data_last = false, reuse_load = false,
             register_load = false;
        bool delayed_last_flow = false, clear_last_flow = false,
             last_instruction_rise = false, delayed_last_instruction_rise = false;
        bool bias_output_valid = false, rf_read_trigger = false,
             last_instruction_read_trigger = false;
        RfBlock delayed_data{}, twice_delayed_data{}, direct_operand_data{};
        uint8_t delayed_input_switch = 0, shift_count = 0;

        OutState output_state = OutState::NO_INPUT, delayed_output_state =
                                                        OutState::NO_INPUT;
        std::array<OutStage, 2> output_pipe{};
        bool no_input = false, one_input = false, select_a_input = false,
             external_b_active = false;

        std::array<uint8_t, 64> combined_data{};
        bool combine_valid = false, combined_byte_select = false,
             delayed_combined_byte_select = false;
        std::array<bool, 4> bias_valid_pipe{};

        FeederOutput output{};
    } current_state{};

    ShiftRegister shifter{};
    ShiftRegisterInput shiftInput(const FeederInput &input) const;
};

}
}

#endif
