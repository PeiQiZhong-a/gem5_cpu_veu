#include "brs/sau/sa_row.hh"

#include <algorithm>

namespace gem5
{
namespace brs
{

void SaRow::reset()
{
    for (auto &array : arrays) {
        array.reset();
    }

    delay = {};
    weightBelow = {};
    peWstrbBelow = 0;
    state = State::Idle;
    streamRow = 0;
}

void SaRow::clock(const SaRowInput &input)
{
    if (!input.resetN) {
        reset();
    }

    const HorizontalInput incoming{input.activeLeft, input.shiftMode, input.enable,
                                   input.accFinish, input.keepMode};

    bool finalDone = false;
    for (std::size_t tile_index = 0; tile_index < arrays.size(); ++tile_index) {
        const std::size_t first_column = tile_index * 4;
        const auto previous_tile_output = arrays[tile_index].evaluate();
        if (tile_index == arrays.size() - 1) {
            finalDone = previous_tile_output.donePulse;
        }
        if (previous_tile_output.donePulse) {
            for (std::size_t row_index = 0; row_index < snapshot.size(); ++row_index) {
                std::copy_n(previous_tile_output.matrix[row_index].data(), 4,
                            snapshot[row_index].data() + first_column);
            }
        }

        const auto &horizontal = tile_index == 0 ? incoming : delay[tile_index - 1];
        SaPeArrayInput tile_input;
        tile_input.actLeft = horizontal.activeLeft;
        tile_input.shiftMode = horizontal.shiftMode;
        tile_input.enable = horizontal.enable;
        tile_input.accFinish = horizontal.accFinish;
        tile_input.keepMode = horizontal.keepMode;
        tile_input.resetN = input.resetN;
        std::copy_n(input.weightAbove.data() + first_column, 4, tile_input.wgtAbove.data());
        tile_input.peWstrb = (input.peWstrb >> first_column) & 0xFu;
        arrays[tile_index].clock(tile_input);
    }

    if (!input.resetN) {
        return;
    }

    if (peWstrbBelow != 0 || input.enable) {
        weightBelow = input.weightAbove;
    }
    if (input.enable) {
        peWstrbBelow = input.peWstrb;
    }
    else if (finalDone) {
        peWstrbBelow = 0;
    }

    std::move_backward(delay.begin(), delay.end() - 1, delay.end());
    delay.front() = incoming;

    switch (state) {
        case State::Idle:
            if (finalDone) {
                state = input.token ? State::Streaming : State::WaitToken;
            }
            break;

        case State::WaitToken:
            if (input.token) {
                state = State::Streaming;
            }
            break;

        case State::Streaming:
            if (streamRow == snapshot.size() - 1) {
                state = State::Idle;
                streamRow = 0;
            }
            else {
                ++streamRow;
            }
            break;
    }
}

SaRowOutput SaRow::evaluate() const
{
    SaRowOutput output;
    output.weightBelow = weightBelow;
    output.peWstrbBelow = peWstrbBelow;
    output.peValid = arrays.front().evaluate().donePulse;
    output.osValid = arrays.back().evaluate().donePulse;
    output.scoreRow = snapshot[streamRow];
    output.streamValid = state == State::Streaming;
    output.token = output.streamValid && streamRow == snapshot.size() - 1;

    return output;
}

} // namespace brs
} // namespace gem5
