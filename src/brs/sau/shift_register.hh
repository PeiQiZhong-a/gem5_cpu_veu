#ifndef __BRS_SAU_SHIFT_REGISTER_HH__
#define __BRS_SAU_SHIFT_REGISTER_HH__

#include "brs/sau/register_file_in.hh"

namespace gem5
{
namespace brs
{

struct ShiftRegisterInput
{
    RfBlock data_i{};
    bool EN_i = false, data_last_i = false, data_x_continue_i = false;
    uint8_t conv_kernal_i = 0;
    bool stride_flag = false;
};

struct ShiftRegisterOutput
{
    RfBlock data_o{};
    bool data_valid_o = false, data_last_o = false, data_almost_last_o = false;
};

class ShiftRegister
{
  public:
    void reset();
    ShiftRegisterOutput evaluate(const ShiftRegisterInput &input) const;
    void clock(const ShiftRegisterInput &input);

  private:
    using StrideBuffer = std::array<uint8_t, 64>;
    StrideBuffer strideBuffer(const ShiftRegisterInput &input) const;
    RfBlock shift_data{};
    StrideBuffer stride_data{};
    uint8_t shift_count = 0;
    bool active = false, tail_pending = false, tail_clear = false;
    bool output_valid = false, output_last = false, output_almost_last = false;
};

}
}

#endif
