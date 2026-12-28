#include "brs/memory/dut_kui_memory_model.hh"

#include <stdexcept>

namespace gem5
{
namespace brs
{

DutKuiMemoryModel::DutKuiMemoryModel() : DutKuiMemoryModel(Config{})
{}

DutKuiMemoryModel::DutKuiMemoryModel(Config config)
  : config(config),
    dataCrossbar(DutKuiDataCrossbar::Config{
        config.dataBase,
        config.bankSize,
        config.bankCount,
        config.realBankCount,
        config.crossbarMasterResponseLatency,
        config.crossbarDbusResponseLatency})
{
    if (config.bootRom)
        flash.resize(65536 + config.bankSize * config.realBankCount);
    reset();
}

void
DutKuiMemoryModel::reset()
{
    dma = {};
    bootResponse = {};
    statusRead = false;
    ibusOutstanding = false;
    dbusOutstanding = false;
    veuOutstanding = 0;
    veuAcceptedThisCycle = false;
    ibusAcceptedThisCycle = false;
    dbusAcceptedThisCycle = false;
    acceptedIbus = {};
    acceptedDbus = {};
    acceptedVeu = {};
    pendingVeuRequests.clear();
    issuedVeuRequests.clear();
    previousVeuLockActive = false;
    ibusResponses.clear();
    dbusConverter.reset();
    dataCrossbar.reset();
    controllerRegs = {};
    controllerRegs[5] = 0x100; // SET_PC_IRQ_DEFAULT
    controllerReply = {};
    visibleOutputs = {};
}

bool
DutKuiMemoryModel::instructionMapped(uint32_t address) const
{
    return (config.bootRom && address < 4096) ||
        (address >= config.instBase && address - config.instBase < config.instSize);
}

// Boot ROM uses stream 0 with 32-bit addresses. Reading NEXT_ID submits the
// descriptor, then it polls STATUS until the write response has drained.
void
DutKuiMemoryModel::startDma()
{
    const bool code = dma.dst == config.instBase;
    if (dma.active || !dma.length || dma.length > 65536 || dma.length % 16 ||
        dma.src < FlashBase || dma.src % 16 ||
        uint64_t(dma.src - FlashBase) + dma.length > flash.size() ||
        (code && (dma.length > 4096 || dma.length > config.instSize)) ||
        (!code && (dma.dst < config.dataBase || dma.dst % 32 ||
            uint64_t(dma.dst - config.dataBase) + dma.length >
                uint64_t(config.bankSize) * config.realBankCount)))
        throw std::invalid_argument("Unsupported Yinglong boot DMA descriptor");

    dma.active = true;
    dma.elapsed = dma.received = dma.sent = 0;
    ++dma.id;
    // rom_axi services three 128-bit beats per eight clocks. The data
    // path sustains one beat/cycle with a turnaround for each 4 KiB burst.
    const unsigned beats = dma.length / 16;
    const unsigned tail[] = {0, 6, 7};
    dma.duration = code ? 22 + 8 * (beats / 3) + tail[beats % 3] :
        11 + beats + 16 * ((beats + 255) / 256);
}

uint32_t
DutKuiMemoryModel::dmaReadCycle() const
{
    // QSPI fills the FIFO ahead of the SRAM write port. At a 4 KiB
    // boundary five incoming beats fit before backpressure reaches R.
    const unsigned i = dma.received / 16;
    if (dma.dst == config.instBase && i >= 22) {
        const unsigned phase[] = {0, 2, 3};
        return 35 + 8 * ((i - 22) / 3) + phase[(i - 22) % 3];
    }
    if (i < 5)
        return 7 + i;
    if (i % 256 < 5)
        return 9 + i + 16 * (i / 256 - 1);
    return 9 + i + 16 * (i / 256) - (i % 256 == 5);
}

uint32_t
DutKuiMemoryModel::dmaBeatCycle() const
{
    const unsigned i = dma.sent / 16;
    if (i < 2)
        return 10 + i;
    if (dma.dst == config.instBase && i >= 19)
        return 35 + 8 * ((i - 19) / 3) + (i - 19) % 3;
    // Two buffered words of the next burst can precede the turnaround.
    if (i >= 256 && i % 256 < 2)
        return 12 + i + 16 * (i / 256 - 1);
    return 11 + i + 16 * (i / 256);
}

uint32_t
DutKuiMemoryModel::dmaStatus() const
{
    if (!dma.active)
        return 0;
    // idma_pkg::idma_busy_t. The final response is outstanding even
    // after the data path has drained.
    unsigned status = 2;
    const unsigned remaining = (dma.length - dma.sent) / 16;
    if (remaining)
        status |= 0xa0;
    // A short last burst can finish reading before the preceding write
    // response returns. Use the actual read count for r_dp_busy.
    if (dma.received < dma.length)
        status |= 0x40;
    // The raw coupler tracks outstanding bursts, not words. Three
    // requests fit before the legalizer has to wait for the next slot.
    const unsigned bursts = (dma.length + 4095) / 4096;
    const unsigned period = 256 + 16;
    if (bursts > 1 && dma.elapsed < 265 + (bursts - 2) * period)
        status |= 1;
    if (bursts > 3 && dma.elapsed < 269 + (bursts - 4) * period)
        status |= 0x18;
    return status;
}

bool
DutKuiMemoryModel::bootAccess(const DutKuiDbusRequest &req)
{
    const uint32_t offset = req.address - DmaBase;
    const bool header = req.address == FlashBase || req.address == FlashBase + 4;
    if (!header && offset >= 0x100)
        return false;

    uint32_t value = 0;
    if (header) {
        if (req.isWrite())
            throw std::invalid_argument("Boot flash is read only");
        value = readWord(req.address);
    } else if (req.isWrite()) {
        if (req.writeStrobe != 15 || dma.active)
            throw std::invalid_argument("Invalid boot DMA register write");
        switch (offset) {
          case 0xd0: dma.dst = req.writeData; break;
          case 0xd8: dma.src = req.writeData; break;
          case 0xe0: dma.length = req.writeData; break;
          case 0xd4: case 0xdc: case 0xe4:
            if (req.writeData)
                throw std::invalid_argument("Boot DMA requires 32-bit addresses");
            break;
          default: throw std::invalid_argument("Unknown boot DMA register");
        }
    } else if (offset == 0x44) {
        startDma();
        value = dma.id;
    } else if (offset == 0x04) {
        statusRead = true;
    } else {
        throw std::invalid_argument("Unknown boot DMA register");
    }
    bootResponse = {header ? 2u : 3u, {true, req.isWrite(), value}};
    return true;
}

void
DutKuiMemoryModel::advanceBoot(DutKuiMemoryOutputs &outputs)
{
    // Sample the AXI-Lite read data two edges after the DBus request.
    if (bootResponse.remainingCycles) {
        if (--bootResponse.remainingCycles == 1 && statusRead) {
            bootResponse.response.readData = dmaStatus();
            statusRead = false;
        }
        if (!bootResponse.remainingCycles) {
            outputs.dbus = bootResponse.response;
            dbusOutstanding = false;
        }
    }
    if (dbusAcceptedThisCycle && bootAccess(acceptedDbus)) {
        dbusAcceptedThisCycle = false;
        acceptedDbus = {};
    }
    if (!dma.active)
        return;
    ++dma.elapsed;
    if (dma.received < dma.length && dma.elapsed == dmaReadCycle()) {
        outputs.dmaRead = true;
        for (unsigned lane = 0; lane < 16; ++lane)
            outputs.dmaReadData[lane] =
                flash[dma.src - FlashBase + dma.received + lane];
        dma.received += 16;
        dma.fifo.push_back(outputs.dmaReadData);
    }
    if (dma.sent < dma.length && dma.elapsed == dmaBeatCycle()) {
        if (dma.fifo.empty())
            throw std::logic_error("Boot DMA write without a flash read");
        outputs.dmaWrite = true;
        outputs.dmaData = dma.fifo.front();
        dma.fifo.pop_front();
        for (unsigned lane = 0; lane < 16; ++lane)
            writeByte(dma.dst + dma.sent + lane, outputs.dmaData[lane]);
        dma.sent += 16;
        outputs.dmaLast = dma.sent == dma.length || dma.sent % 4096 == 0;
    }
    if (dma.elapsed == dma.duration) {
        if (dma.sent != dma.length)
            throw std::logic_error("Incomplete boot DMA transfer");
        dma.active = false;
        outputs.dmaDone = true;
    }
}

bool
DutKuiMemoryModel::dataMapped(uint32_t address) const
{
    return dataCrossbar.decodeBank(address) >= 0;
}

bool
DutKuiMemoryModel::acceptIbus(const DutKuiIbusRequest &request)
{
    if (ibusOutstanding || ibusAcceptedThisCycle) {
        return false;
    }
    acceptedIbus = request;
    ibusAcceptedThisCycle = true;
    ibusOutstanding = true;
    return true;
}

bool
DutKuiMemoryModel::acceptDbus(
    const DutKuiDbusRequest &request, bool veuLockActive)
{
    if (dbusOutstanding || dbusAcceptedThisCycle) {
        return false;
    }
    acceptedDbus = request;
    dbusAcceptedThisCycle = true;
    dbusOutstanding = true;
    (void)veuLockActive;
    return true;
}

bool
DutKuiMemoryModel::acceptVeu(const DutKuiVeuRequest &request)
{
    if (veuAcceptedThisCycle ||
        veuOutstanding >= config.maxVeuOutstanding) {
        return false;
    }
    acceptedVeu = request;
    veuAcceptedThisCycle = true;
    ++veuOutstanding;
    return true;
}

DutKuiMemoryOutputs
DutKuiMemoryModel::advance(
    bool veuLockActive, const SauMemoryOutput &sau)
{
    DutKuiMemoryOutputs outputs;

    auto advance = [](auto &queue, auto &output) {
        for (auto &entry : queue) {
            if (entry.remainingCycles > 0) {
                --entry.remainingCycles;
            }
        }
        if (!queue.empty() && queue.front().remainingCycles == 0) {
            output = queue.front().response;
            queue.pop_front();
        }
    };

    advance(ibusResponses, outputs.ibus);
    if (outputs.ibus.valid) {
        ibusOutstanding = false;
    }

    if (ibusAcceptedThisCycle) {
        DutKuiIbusResponse response;
        response.valid = true;
        // dut_kui.sv presents the CPU's original IBus address at its CPU
        // boundary, then aligns the SRAM-side address to the 128-bit line.
        const uint32_t base = acceptedIbus.address & ~uint32_t{0x0f};
        if (instructionMapped(base)) {
            for (uint32_t word = 0; word < 4; ++word) {
                response.readData[word] = readWord(base + word * 4);
            }
        }
        const bool rom = config.bootRom && base < 4096;
        ibusResponses.push_back({rom ? 6u : config.ibusResponseLatency, response});
    }

    if (veuAcceptedThisCycle) {
        pendingVeuRequests.push_back(acceptedVeu);
    }

    const SramConverter32To256Output converterBefore =
        dbusConverter.evaluate();
    const DutKuiDataCrossbarOutputs crossbarBefore =
        dataCrossbar.evaluate();

    if (config.bootRom)
        advanceBoot(outputs);
    Sram32Request dbusInput;
    // dbus_interconnect_axi slave2 bypasses the SRAM width converter.
    // The interconnect registers the request; controller_register responds
    // on the following edge with the old word, including on byte writes.
    if (controllerReply.valid) {
        outputs.dbus = controllerReply;
        controllerReply = {};
        dbusOutstanding = false;
    }
    constexpr uint32_t CtrlBase = 0x4001e000;
    const uint32_t offset = acceptedDbus.address - CtrlBase;
    if (dbusAcceptedThisCycle && offset < controllerRegs.size() * 4) {
        const unsigned index = offset / 4;
        controllerReply.valid = true;
        controllerReply.isWrite = acceptedDbus.isWrite();
        // CTRL/STAT return zero on this CPU port. The TB consumes
        // the STAT write separately in processDutKuiMemoryCycle.
        if (index > 1) {
            auto &word = controllerRegs[index];
            controllerReply.readData = word;
            for (unsigned byte = 0; byte < 4; ++byte) {
                if (acceptedDbus.writeStrobe & (1u << byte)) {
                    const uint32_t mask = 0xffu << (byte * 8);
                    word = (word & ~mask) | (acceptedDbus.writeData & mask);
                }
            }
        }
        dbusAcceptedThisCycle = false;
        acceptedDbus = {};
    } else if (dbusAcceptedThisCycle && dbusConverter.canAccept()) {
        dbusInput.valid = true;
        dbusInput.address = acceptedDbus.address;
        dbusInput.writeStrobe = acceptedDbus.writeStrobe;
        dbusInput.writeData = acceptedDbus.writeData;
        dbusAcceptedThisCycle = false;
        acceptedDbus = {};
    }
    dbusConverter.clock(dbusInput, crossbarBefore.dbus);

    DutKuiDataCrossbarInputs crossbarInputs;
    crossbarInputs.dbus = converterBefore.sram;
    crossbarInputs.masters[
        static_cast<uint8_t>(DutKuiDataMaster::Sau)] = sau.request;
    crossbarInputs.crossbarStart[
        static_cast<uint8_t>(DutKuiDataMaster::Sau)] = sau.crossbarStart;
    crossbarInputs.crossbarDone[
        static_cast<uint8_t>(DutKuiDataMaster::Sau)] = sau.crossbarDone;

    if (!pendingVeuRequests.empty()) {
        const DutKuiVeuRequest &request = pendingVeuRequests.front();
        Sram256Request &veu = crossbarInputs.masters[
            static_cast<uint8_t>(DutKuiDataMaster::Veu)];
        veu.valid = true;
        veu.address = request.address;
        veu.writeStrobe = request.isWrite ? request.writeStrobe : 0;
        veu.writeData = request.data;
    }
    crossbarInputs.crossbarStart[
        static_cast<uint8_t>(DutKuiDataMaster::Veu)] =
        veuLockActive && !previousVeuLockActive;
    crossbarInputs.crossbarDone[
        static_cast<uint8_t>(DutKuiDataMaster::Veu)] =
        !veuLockActive && previousVeuLockActive;

    dataCrossbar.clock(crossbarInputs);
    const DutKuiDataCrossbarOutputs crossbarAfter =
        dataCrossbar.evaluate();
    // These are the response pins made visible by this edge. The old
    // crossbarBefore values were sampled as inputs above and must not be
    // returned again, or the outer tick engine would insert an implicit
    // extra cycle.
    outputs.sau = crossbarAfter.masters[
        static_cast<uint8_t>(DutKuiDataMaster::Sau)];
    outputs.masterAccepted = crossbarAfter.acceptedMaster;
    outputs.masterDropped = crossbarAfter.droppedMaster;
    outputs.bankRequest = crossbarAfter.bankRequest;
    outputs.sameBankCollision = crossbarAfter.sameBankCollision;
    if (crossbarAfter.masters[
            static_cast<uint8_t>(DutKuiDataMaster::Veu)].valid &&
        !issuedVeuRequests.empty()) {
        const DutKuiVeuRequest completed = issuedVeuRequests.front();
        issuedVeuRequests.pop_front();
        DutKuiVeuResponse response;
        response.valid = true;
        response.transactionId = completed.transactionId;
        response.isWrite = completed.isWrite;
        response.readData =
            crossbarAfter.masters[
                static_cast<uint8_t>(DutKuiDataMaster::Veu)].readData;
        if (completed.isWrite) {
            outputs.veuWrite = response;
        } else {
            outputs.veuRead = response;
        }
        if (veuOutstanding > 0) {
            --veuOutstanding;
        }
    }
    if (crossbarAfter.acceptedMaster[
            static_cast<uint8_t>(DutKuiDataMaster::Veu)] &&
        !pendingVeuRequests.empty()) {
        issuedVeuRequests.push_back(pendingVeuRequests.front());
        pendingVeuRequests.pop_front();
    }

    const SramConverter32To256Output converterAfter =
        dbusConverter.evaluate();
    if (converterAfter.master.valid) {
        outputs.dbus.valid = true;
        outputs.dbus.isWrite = converterAfter.master.isWrite;
        outputs.dbus.readData = converterAfter.master.readData;
        dbusOutstanding = false;
    }

    previousVeuLockActive = veuLockActive;
    ibusAcceptedThisCycle = false;
    veuAcceptedThisCycle = false;
    acceptedIbus = {};
    acceptedVeu = {};
    return outputs;
}

void
DutKuiMemoryModel::clockEdge(
    bool veuLockActive, const SauMemoryOutput &sau)
{
    visibleOutputs = advance(veuLockActive, sau);
}

DutKuiMemoryOutputs
DutKuiMemoryModel::clock(
    bool veuLockActive, const SauMemoryOutput &sau)
{
    clockEdge(veuLockActive, sau);
    return visibleOutputs;
}

void
DutKuiMemoryModel::writeByte(uint32_t address, uint8_t value)
{
    if (config.bootRom && address - FlashBase < flash.size()) {
        flash[address - FlashBase] = value;
    } else if (instructionMapped(address)) {
        instructionMemory[address] = value;
    } else {
        dataCrossbar.writeByte(address, value);
    }
}

uint8_t
DutKuiMemoryModel::readByte(uint32_t address) const
{
    if (config.bootRom && address - FlashBase < flash.size())
        return flash[address - FlashBase];
    if (instructionMapped(address)) {
        const auto found = instructionMemory.find(address);
        return found == instructionMemory.end() ? 0 : found->second;
    }
    return dataCrossbar.readByte(address);
}

void
DutKuiMemoryModel::writeWord(uint32_t address, uint32_t value)
{
    for (uint32_t byte = 0; byte < 4; ++byte) {
        writeByte(address + byte,
                  static_cast<uint8_t>(value >> (byte * 8)));
    }
}

uint32_t
DutKuiMemoryModel::readWord(uint32_t address) const
{
    uint32_t value = 0;
    for (uint32_t byte = 0; byte < 4; ++byte) {
        value |= static_cast<uint32_t>(readByte(address + byte)) <<
            (byte * 8);
    }
    return value;
}

} // namespace brs
} // namespace gem5
