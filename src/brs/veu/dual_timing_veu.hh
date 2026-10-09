#ifndef __BRS_DUAL_TIMING_VEU_HH__
#define __BRS_DUAL_TIMING_VEU_HH__

#include <array>
#include <fstream>
#include <functional>
#include <vector>
#include "brs/veu/timing_veu.hh"

namespace gem5 { namespace brs {

// CPU-visible dual VEU endpoint. CSR 0x108 selects the destination of later
// VEU CSR/vector instructions. Each core retains independent CSR state.
// This study fabric replaces the original single-VEU memory path, with three
// 32 KiB single-access banks. CPU DBus is held while either VEU is active;
// SAU/DMA concurrency is deliberately outside this endpoint's contract.
class DualTimingVeu : public VeuEndpoint
{
  public:
    std::array<TimingVeu,2> units;
    using ReadByte = std::function<uint8_t(uint32_t)>;
    using WriteByte = std::function<void(uint32_t,uint8_t)>;
    DualTimingVeu(unsigned count, const VeuTimingConfig &config,
                  ReadByte read, WriteByte write, const std::string &trace);
    void reset() override;
    VeuResponse evaluate() const override;
    void clock(const VeuRequest &request) override;
    bool busy() const;
    bool operationBusy() const override { return busy(); }
    unsigned count() const { return unitCount; }
  private:
    struct Pending { unsigned core; TimingVeuMemoryRequest request; uint64_t due; };
    unsigned unitCount, selected=0, responseCore=0;
    bool selectorResponse=false;
    uint32_t selectorData=0;
    uint64_t cycle=0;
    std::array<unsigned,3> owner{};
    std::array<std::optional<TimingVeuMemoryRequest>,2> denied;
    std::vector<Pending> pending;
    ReadByte readByte;
    WriteByte writeByte;
    std::ofstream fabricTrace;
    int bank(uint64_t address) const;
};
} }
#endif
