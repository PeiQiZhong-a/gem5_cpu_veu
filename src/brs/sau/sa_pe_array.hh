#ifndef __BRS_SAU_SA_PE_ARRAY_HH__
#define __BRS_SAU_SA_PE_ARRAY_HH__

#include <array>
#include <cstdint>

#include "brs/sau/sa_pe.hh"

namespace gem5
{
namespace brs
{

struct SaPeArrayInput
{
    std::array<int8_t, 4> actLeft{};
    std::array<int8_t, 4> wgtAbove{};
    uint8_t peWstrb = 0;
    uint8_t shiftMode = 0;
    bool enable = false;
    bool accFinish = false;
    bool keepMode = false;
    bool resetN = true;
};

struct SaPeArrayOutput
{
    std::array<std::array<int32_t, 4>, 4> matrix{};
    bool donePulse = false;
};

class SaPeArray
{
  public:
    void reset();
    void clock(const SaPeArrayInput &input);
    SaPeArrayOutput evaluate() const;

  private:
    std::array<std::array<SaPe, 4>, 4> pes{};
    uint8_t peWstrbD1 = 0;
    bool shiftHighD1 = false;
    bool keepModeD1 = false;
    bool accFinishD1 = false;
    bool macEnD1 = false;
    bool macEnD2 = false;
    bool macClearP3Reg = false;
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_SA_PE_ARRAY_HH__
