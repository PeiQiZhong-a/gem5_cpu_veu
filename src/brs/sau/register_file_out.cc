#include "brs/sau/register_file_out.hh"

#include <algorithm>
#include <cstddef>

namespace gem5
{
namespace brs
{

void RegisterFileOut::reset()
{
    count = {};
    base = {};
    stage = {};
    writeAddress = 0;
    accumDone = false;
    registerOutState = false;
    registerOutStateD = false;

    readD1 = {};
    writeD2 = {};
    finishPipe = 0;
}

const RegisterFileOutBeat &RegisterFileOut::cachedAt(uint8_t address) const
{
    return banks[address >> 7][address & 0x7f];
}

void RegisterFileOut::clock(const RegisterFileOutInput &input)
{
    if (!input.resetN) {
        reset();
        return;
    }

    const bool accumMode = !registerOutState;
    const bool idle = input.coreState == registerfile_state_e::IDLE;
    const bool unloadRequest =
        input.coreState == registerfile_state_e::REGISTER_UNLOAD && accumDone;

    // 更新卸载流水线前，先采样沿前的写回级。
    finishPipe =
        static_cast<uint8_t>(((finishPipe << 1) | (writeD2.last ? 1u : 0u)) & 0xFu);

    writeD2 = readD1;

    readD1.address = input.unload.address;
    readD1.valid = input.unload.valid;
    readD1.last = input.unload.last;
    if (input.unload.valid) {
        const auto local_address = input.unload.localAddress;
        // 宽位输出用地址的 bit 0 选择 bank，位 [7:1] 选择物理行。
        readD1.data = input.shiftFlag ? banks[local_address & 1U][local_address >> 1]
                                      : cachedAt(local_address);
    }

    // 暂存的最后一笔写入可在开始卸载的同一时钟沿提交。
    if (accumMode && stage.valid) {
        if (stage.wide) {
            std::copy_n(stage.wideData.begin(), Sram256Bytes,
                        banks[0][stage.address & 0x7f].begin());
            std::copy_n(stage.wideData.begin() + Sram256Bytes, Sram256Bytes,
                        banks[1][stage.address & 0x7f].begin());
        }
        else
            banks[stage.address >> 7][stage.address & 0x7f] = stage.data;
    }

    stage.valid = accumMode && input.resultValid;
    if (accumMode) {
        stage.address = writeAddress;
        stage.data = input.resultBytes;
        stage.wideData = input.resultWideBytes;
        stage.wide = input.shiftFlag;
    }

    registerOutStateD = registerOutState;
    registerOutState = unloadRequest;

    if (idle) {
        accumDone = false;
    }
    if (!input.resultValid) {
        return;
    }

    std::size_t axis = 0;
    while (axis < count.size() && count[axis] == ((input.burst[axis] - 1u) & 0x3fu)) {
        count[axis] = 0;
        ++axis;
    }

    if (axis == count.size()) {
        writeAddress = 0;
        base = {};
        accumDone = !idle;
        return;
    }

    ++count[axis];
    if (axis == 0) {
        writeAddress = static_cast<uint8_t>(writeAddress + input.step[axis]);
    }
    else {
        writeAddress = static_cast<uint8_t>(base[axis - 1] + input.step[axis]);
        std::fill_n(base.begin(), axis, writeAddress);
    }
}

RegisterFileOutOutput RegisterFileOut::evaluate() const
{
    auto output = writeD2;
    output.writeFinished = (finishPipe & 0x8u) != 0;

    return output;
}

} // namespace brs
} // namespace gem5
