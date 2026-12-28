#ifndef __BRS_SAU_TRANSPOSER_TINY_HH__
#define __BRS_SAU_TRANSPOSER_TINY_HH__

#include "brs/sau/register_file_in.hh"

namespace gem5
{
namespace brs
{

// transposer_tiny.v 的 32×32 字节专用实现，采用 MODULE_TEST 关闭时的普通布局。
// 输出端口经过寄存。evaluate() 只读取当前状态。
struct TransposerInput
{
    RfBlock row{};
    bool en = false;
    bool en_o = false;
    bool transpose = false;
    bool reuse = false;
    bool clear = false;
    bool disable_fetch_ahead = false; // 结果输出阶段共享 T1
};

struct TransposerOutput
{
    RfBlock data{};
    bool ready = true;
    bool ready_o = false;
    bool valid = false;
    bool last = false;
    bool error = false;
};

class TransposerTiny
{
  public:
    explicit TransposerTiny(bool fetch_ahead = false) : fetchAhead(fetch_ahead) {}

    void reset()
    {
        output = {};
        inputRowIndex = outputBeatIndex = 0;
    }

    TransposerOutput evaluate() const { return output; }

    void clock(const TransposerInput &input)
    {
        if (input.clear) {
            rows = {};
            reset();
            return;
        }
        const bool lastInputRow = inputRowIndex == 31;
        const bool lastOutputBeat = outputBeatIndex == 31;
        const unsigned fetchIndex =
            fetchAhead && !input.disable_fetch_ahead && input.transpose && input.en_o
                ? (outputBeatIndex + 1U) & 31U
                : outputBeatIndex;
        TransposerOutput nextOutput = output;
        nextOutput.valid = input.en_o;
        nextOutput.last = input.en_o && lastOutputBeat;
        if (input.en_o && lastOutputBeat)
            nextOutput.ready = true;
        else if (input.en && lastInputRow)
            nextOutput.ready = false;
        if (input.en_o && lastOutputBeat && !input.reuse)
            nextOutput.ready_o = false;
        else if (input.en && lastInputRow)
            nextOutput.ready_o = true;
        if (lastOutputBeat)
            nextOutput.error = false;
        else if (!output.ready && input.en)
            nextOutput.error = true;
        nextOutput.data = {};
        if (output.ready_o || (input.en && lastInputRow)) {
            auto getInputRow = [&](unsigned rowIndex) -> const RfBlock & {
                return input.en && rowIndex == inputRowIndex ? input.row : rows[rowIndex];
            };
            if (input.transpose) {
                for (unsigned columnIndex = 0; columnIndex < 32; ++columnIndex)
                    nextOutput.data[columnIndex] =
                        getInputRow(31 - columnIndex)[fetchIndex];
            }
            else
                nextOutput.data = getInputRow(fetchIndex);
        }
        if (input.en) {
            rows[inputRowIndex] = input.row;
            inputRowIndex = (inputRowIndex + 1U) & 31U;
        }
        if (input.en_o)
            outputBeatIndex = (outputBeatIndex + 1U) & 31U;
        output = nextOutput;
    }

  private:
    bool fetchAhead;
    unsigned inputRowIndex = 0, outputBeatIndex = 0;
    std::array<RfBlock, 32> rows{};
    TransposerOutput output{};
};

}
}

#endif
