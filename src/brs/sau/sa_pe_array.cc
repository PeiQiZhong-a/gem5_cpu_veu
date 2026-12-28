#include "brs/sau/sa_pe_array.hh"

#include <cstddef>

namespace gem5
{
namespace brs
{

void SaPeArray::reset()
{
    for (auto &row : pes) {
        for (auto &pe : row) {
            pe.reset();
        }
    }

    peWstrbD1 = 0;
    shiftHighD1 = false;
    keepModeD1 = false;
    accFinishD1 = false;
    macEnD1 = false;
    macEnD2 = false;
}

void SaPeArray::clock(const SaPeArrayInput &input)
{
    if (!input.resetN) {
        reset();
    }

    SaPeInput peInput;
    peInput.shift8LowP1 = input.shiftMode == 0b10;
    peInput.shift8HighP2 = shiftHighD1;
    peInput.macAddEnP3 = macEnD2;
    peInput.macClearP3 = macClearP3Reg;

    for (std::size_t row_index = 0; row_index < pes.size(); ++row_index) {
        peInput.act = input.actLeft[pes.size() - 1 - row_index];

        for (std::size_t column_index = 0; column_index < pes[row_index].size();
             ++column_index) {
            peInput.wgt = input.wgtAbove[column_index];
            peInput.enP1 = (peWstrbD1 & (1u << column_index)) != 0;
            pes[row_index][column_index].clock(peInput);
        }
    }

    // RTL 中该寄存器在每个时钟沿采样，复位期间也一样。
    macClearP3Reg = accFinishD1 && !keepModeD1;

    if (input.resetN) {
        peWstrbD1 = input.peWstrb;
        shiftHighD1 = input.shiftMode == 0b11;
        keepModeD1 = input.keepMode;
        accFinishD1 = input.accFinish;
        macEnD2 = macEnD1;
        macEnD1 = input.enable;
    }
}

SaPeArrayOutput SaPeArray::evaluate() const
{
    SaPeArrayOutput output;
    output.donePulse = accFinishD1;

    for (std::size_t row_index = 0; row_index < pes.size(); ++row_index) {
        for (std::size_t column_index = 0; column_index < pes[row_index].size();
             ++column_index) {
            output.matrix[row_index][column_index] =
                pes[row_index][column_index].evaluate();
        }
    }

    return output;
}

} // namespace brs
} // namespace gem5
