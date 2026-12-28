#ifndef __BRS_SAU_SA_ROW_HH__
#define __BRS_SAU_SA_ROW_HH__

#include <array>
#include <cstddef>
#include <cstdint>

#include "brs/sau/sa_pe_array.hh"

namespace gem5
{
namespace brs
{

inline constexpr std::size_t SaRowColumns = 32;

struct SaRowInput
{
    std::array<int8_t, 4> activeLeft{};
    std::array<int8_t, SaRowColumns> weightAbove{};
    uint32_t peWstrb = 0;
    uint8_t shiftMode = 0;
    bool enable = false;
    bool accFinish = false;
    bool keepMode = false;
    bool token = false;
    bool resetN = true;
};

struct SaRowOutput
{
    std::array<int8_t, SaRowColumns> weightBelow{};
    std::array<int32_t, SaRowColumns> scoreRow{};
    uint32_t peWstrbBelow = 0;
    bool peValid = false;
    bool osValid = false;
    bool streamValid = false;
    bool token = false;
};

class SaRow
{
  public:
    void reset();
    void clock(const SaRowInput &input);
    SaRowOutput evaluate() const;

  private:
    static constexpr std::size_t TileCount = SaRowColumns / 4;

    struct HorizontalInput
    {
        std::array<int8_t, 4> activeLeft{};
        uint8_t shiftMode = 0;
        bool enable = false;
        bool accFinish = false;
        bool keepMode = false;
    };

    enum class State {
        Idle,
        WaitToken,
        Streaming
    };

    std::array<SaPeArray, TileCount> arrays{};
    std::array<HorizontalInput, TileCount - 1> delay{};
    std::array<std::array<int32_t, SaRowColumns>, 4> snapshot{};
    std::array<int8_t, SaRowColumns> weightBelow{};
    uint32_t peWstrbBelow = 0;
    State state = State::Idle;
    std::size_t streamRow = 0;
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_SA_ROW_HH__
