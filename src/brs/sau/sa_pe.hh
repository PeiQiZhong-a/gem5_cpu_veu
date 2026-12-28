#ifndef __BRS_SAU_SA_PE_HH__
#define __BRS_SAU_SA_PE_HH__

#include <cstdint>

namespace gem5
{
namespace brs
{

struct SaPeInput
{
    int8_t act = 0;
    int8_t wgt = 0;
    bool enP1 = false;
    bool shift8LowP1 = false;
    bool shift8HighP2 = false;
    bool macAddEnP3 = false;
    bool macClearP3 = false;
};

class SaPe
{
  public:
    void clock(const SaPeInput &input);
    void reset();
    int32_t evaluate() const;

  private:
    int32_t product = 0;
    int32_t stagedProduct = 0;
    int32_t sum = 0;
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_SA_PE_HH__
