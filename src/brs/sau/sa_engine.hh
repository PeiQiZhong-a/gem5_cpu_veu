#ifndef __BRS_SAU_SA_ENGINE_HH__
#define __BRS_SAU_SA_ENGINE_HH__

#include "brs/sau/sa_row.hh"

namespace gem5
{
namespace brs
{

struct SaEngineInput
{
    std::array<int8_t, 32> activeLeft{};
    std::array<int8_t, SaRowColumns> weightAbove{};
    std::array<int16_t, SaRowColumns> biasAbove{};
    uint16_t calcCycles = 0;
    uint8_t calcMode = 0;
    uint8_t flowMode = 0;
    uint8_t registerMode = 0;
    uint8_t cutbit = 0;
    bool shiftMode = false;
    bool shiftCtl = false;
    bool pointwiseBias = false;
    bool enable = false;
    bool outputStart = false;
    bool outputReady = true;
    bool resetN = true;
};

struct SaEngineOutput
{
    std::array<int16_t, SaRowColumns> scoreRow{};
    uint8_t rowIndex = 0;
    bool rowValid = false;
    bool storageReady = false;
    bool peFinish = false;
    bool calcFinish = false;
};

class SaEngine
{
  public:
    void reset();
    void clock(const SaEngineInput &input);
    SaEngineOutput evaluate() const;

  private:
    static constexpr std::size_t GroupSize = 4;
    static constexpr std::size_t MacroRows = 32 / GroupSize;
    static constexpr std::size_t MacroCols = SaRowColumns / GroupSize;

    struct RowControl
    {
        uint8_t shiftMode = 0;
        bool keepMode = false;
        bool enable = false;
    };

    std::array<SaRow, MacroRows> rows{};
    std::array<RowControl, MacroRows - 1> controlDelay{};
    std::array<bool, MacroRows> finishDelay{};
    std::array<std::array<int8_t, 32>, MacroRows - 1> activeDelay{};
    std::array<std::array<int8_t, SaRowColumns>, MacroCols - 1> weightDelay{};
    std::array<uint32_t, MacroCols - 1> maskDelay{};

    uint16_t calcCount = 0;
    uint32_t singleColumn = 1;
    uint8_t rowCount = 0;
    bool internalFinish = false;
    bool enableD1 = false;
    bool outputToken = false;
    SaEngineOutput output{};
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_SA_ENGINE_HH__
