#ifndef __BRS_SAU_REGISTER_FILE_OUT_HH__
#define __BRS_SAU_REGISTER_FILE_OUT_HH__

#include <array>
#include <cstdint>

#include "brs/memory/sram_256_protocol.hh"
#include "brs/sau/scheduler.hh"

namespace gem5
{
namespace brs
{

using RegisterFileOutBeat = std::array<uint8_t, Sram256Bytes>;

struct RegisterFileOutUnloadInput
{
    uint8_t localAddress = 0;
    uint32_t address = 0;
    bool valid = false;
    bool last = false;
};

struct RegisterFileOutInput
{
    // INT8 模式下，第 i 个字节对应 sa_result_in_i[8*i +: 8]。
    RegisterFileOutBeat resultBytes{};

    // 各维依次为 X、Y、flow、指令。
    std::array<uint8_t, 4> step{1, 0, 0, 0};
    std::array<uint8_t, 4> burst{1, 1, 1, 1};

    RegisterFileOutUnloadInput unload{};
    registerfile_state_e coreState = registerfile_state_e::IDLE;
    bool resultValid = false;
    bool resetN = true;
    // 可选的宽位输出接口，TimingSau 尚未启用此接口。
    std::array<uint8_t, 2 * Sram256Bytes> resultWideBytes{};
    bool shiftFlag = false;
};

struct RegisterFileOutOutput
{
    RegisterFileOutBeat data{};
    uint32_t address = 0;
    bool valid = false;
    bool last = false;
    bool writeFinished = false;
};

class RegisterFileOut
{
  public:
    void reset();
    void clock(const RegisterFileOutInput &input);
    RegisterFileOutOutput evaluate() const;

    uint8_t nextWriteAddress() const { return writeAddress; }

    bool resultAccumDone() const { return accumDone; }

    bool unloadActive() const { return registerOutState; }

    bool unloadStart() const { return registerOutState && !registerOutStateD; }

    const RegisterFileOutBeat &cachedAt(uint8_t address) const;

  private:
    struct WriteStage
    {
        RegisterFileOutBeat data{};
        std::array<uint8_t, 2 * Sram256Bytes> wideData{};
        bool wide = false;
        uint8_t address = 0;
        bool valid = false;
    };

    std::array<std::array<RegisterFileOutBeat, 128>, 2> banks{};
    std::array<uint8_t, 4> count{};
    std::array<uint8_t, 3> base{};
    WriteStage stage{};
    uint8_t writeAddress = 0;
    bool accumDone = false;
    bool registerOutState = false;
    bool registerOutStateD = false;

    RegisterFileOutOutput readD1{};
    RegisterFileOutOutput writeD2{};
    uint8_t finishPipe = 0;
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_REGISTER_FILE_OUT_HH__
