#include "brs/pipeline_mini_cpu.hh"

#include "base/logging.hh"
#include "base/output.hh"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>

#include "sim/sim_exit.hh"
#include "mem/packet_access.hh"

namespace gem5
{

namespace
{

brs::DutKuiMemoryModel::Config
makeDutKuiMemoryConfig(const PipelineMiniCPUParams &p)
{
    brs::DutKuiMemoryModel::Config config;
    config.bootRom = !p.tb_boot_rom_file.empty();
    config.instBase = static_cast<uint32_t>(p.tb_inst_base);
    config.instSize = static_cast<uint32_t>(p.tb_inst_size);
    config.dataBase = static_cast<uint32_t>(p.tb_data_base);
    fatal_if(!p.tb_data_bank_size || p.tb_data_bank_size > 0xffffffffULL ||
             p.tb_data_size % p.tb_data_bank_size ||
             p.tb_data_size / p.tb_data_bank_size < config.realBankCount ||
             p.tb_data_size / p.tb_data_bank_size > 4,
             "Invalid dut_kui SRAM bank geometry");
    config.bankSize = p.tb_data_bank_size;
    config.bankCount = p.tb_data_size / config.bankSize;
    return config;
}

} // anonymous namespace

bool
PipelineMiniCPU::CpuRequestPort::recvTimingResp(PacketPtr pkt)
{
    if (kind == PortKind::Inst) {
        return owner->completeTimingFetch(pkt);
    }
    if (kind == PortKind::Veu) {
        return owner->completeTimingVeu(pkt);
    }
    return owner->completeTimingData(pkt);
}

void
PipelineMiniCPU::CpuRequestPort::recvReqRetry()
{
    if (kind == PortKind::Inst) {
        owner->retryInstFetch();
    } else if (kind == PortKind::Veu) {
        owner->retryVeuRequest();
    } else {
        owner->retryDataRequest();
    }
}

PipelineMiniCPU::PipelineMiniCPU(const PipelineMiniCPUParams &p)
    : ClockedObject(p),
      maxCycles(p.max_cycles),
      resetCyclesRemaining(p.reset_cycles),
      textBase(p.text_base),
      entryPoint(p.entry_point),
      system(p.system),
      configuredExternalIrq(p.irq_external),
      configuredSoftwareIrq(p.irq_software),
      configuredTimerIrq(p.irq_timer),
      core(),
      tickEvent([this] { processTick(); }, name()),
      programFile(p.program_file),
      elfFile(p.elf_file),
      preloadedProgram(p.preloaded_program),
      preloadedProgramSize(p.preloaded_program_size),
      dmemHexFile(p.dmem_hex_file),
      dmemBase(p.dmem_base),
      pipeStats(this),
      instRequestorId(p.system->getRequestorId(this, "inst")),
      dataRequestorId(p.system->getRequestorId(this, "data")),
      veuRequestorId(p.system->getRequestorId(this, "veu")),
      tbMemoryEnabled(p.tb_memory_enabled),
      tbBootRomFile(p.tb_boot_rom_file),
      tbImemImageFile(p.tb_imem_image_file),
      tbDmemImageFile(p.tb_dmem_image_file),
      tbInstBase(p.tb_inst_base),
      tbInstSize(p.tb_inst_size),
      tbDataBase(p.tb_data_base),
      tbDataStorageSize(3 * p.tb_data_bank_size),
      dutKuiMemory(makeDutKuiMemoryConfig(p)),
      bootMcycle(p.boot_mcycle),
      bootBtbIndex(p.boot_btb_index),
      sauTraceFile(p.sau_trace_file),
      cycleTraceFile(p.cycle_trace_file),
      instPort(name() + ".inst_port", this, CpuRequestPort::PortKind::Inst),
      dataPort(name() + ".data_port", this, CpuRequestPort::PortKind::Data),
      veuPort(name() + ".veu_port", this, CpuRequestPort::PortKind::Veu),
      icacheEnabled(p.icache_enabled),
      icacheSize(p.icache_size),
      icacheLineSize(p.icache_line_size),
      icacheNumLines(0),
      frontendBurstBytes(p.frontend_burst_bytes)
{
    fatal_if(frontendBurstBytes != 16,
             "PipelineMiniCPU frontend currently models 16-byte RV-NEW bursts");
    const auto sauBackend = brs::parseSauBackend(p.sau_model);
    if (sauBackend == brs::SauBackend::Timing || sauBackend == brs::SauBackend::Baseline) {
        fatal_if(!tbMemoryEnabled, "TimingSAU requires DutKuiMemoryModel");
        timingSau.enableExperimentalModes(sauBackend == brs::SauBackend::Timing);
        core.attachSauEndpoint(timingSau);
    } else if (sauBackend != brs::SauBackend::Stub) {
        fatal("Unsupported sau_model: %s", p.sau_model.c_str());
    }
    core.yinglongMultiplier = tbMemoryEnabled;
    core.enableBranchPrediction(tbMemoryEnabled && p.enable_btb);
    core.configureFrontend(p.instr_fifo_depth, p.frontend_burst_bytes);
    core.configureTextEndTermination(true);
    core.configureFakeVeu(
        p.fake_veu_latency, p.fake_veu_response_data);
    core.setInterruptInputs(
        configuredExternalIrq, configuredSoftwareIrq, configuredTimerIrq);
    core.setDebugInputs(
        p.debug_halt, p.debug_halt_on_reset, p.debug_resume, p.debug_data0);
    core.setDebugInstruction(p.debug_instr, p.debug_instr_valid);
    brs::VeuTimingConfig veuConfig;
    veuConfig.inputFifoDepth = p.veu_input_fifo_depth;
    veuConfig.executeLatency = p.veu_execute_latency;
    veuConfig.executeII = p.veu_execute_ii;
    veuConfig.vsuLatency = p.veu_vsu_latency;
    veuConfig.startupCycles = p.veu_startup_cycles;
    veuConfig.finishCycles = p.veu_finish_cycles;
    veuConfig.timingProfilePath = p.veu_timing_profile;
    veuConfig.cycleTracePath = p.veu_cycle_trace;
    try {
        core.configureTimingVeu(veuConfig);
    } catch (const std::exception &error) {
        fatal("Invalid TimingVEU configuration: %s", error.what());
    }
    core.setTimingVeuMemoryRequestCallback(
        [this](const brs::TimingVeuMemoryRequest &request) {
            return requestVeuTiming(request);
        });
    if (p.veu_model == "timing") {
        core.useTimingVeuEndpoint();
    } else if (p.veu_model == "fake") {
        core.useFakeVeuEndpoint();
    } else {
        fatal("Unsupported veu_model '%s': expected fake or timing",
              p.veu_model.c_str());
    }

    fatal_if(tbMemoryEnabled && icacheEnabled,
             "RTL-testbench memory mode requires the gem5-side I-cache to be disabled");
    fatal_if(tbMemoryEnabled && !elfFile.empty(),
             "RTL-testbench memory mode requires a raw or hex instruction image, not ELF physProxy preload");
    fatal_if(p.tb_inst_base > 0xffffffffULL ||
             p.tb_data_base > 0xffffffffULL ||
             p.tb_inst_size > 0xffffffffULL ||
             p.tb_data_size > 0xffffffffULL ||
             p.entry_point > 0xffffffffULL,
             "RTL-testbench address map must fit in the 32-bit RTL bus");
    fatal_if(!tbBootRomFile.empty() &&
             (!tbMemoryEnabled || entryPoint != 0 || bootMcycle || bootBtbIndex ||
              tbImemImageFile.empty() || tbDmemImageFile.empty()),
             "ROM boot requires reset PC 0, two flash images and no initial state overrides");
    fatal_if(tbMemoryEnabled && tbBootRomFile.empty() &&
             (entryPoint < tbInstBase || entryPoint >= tbInstBase + tbInstSize),
             "RTL-testbench entry point %#llx is outside instruction SRAM "
             "[%#llx, %#llx)",
             static_cast<unsigned long long>(entryPoint),
             static_cast<unsigned long long>(tbInstBase),
             static_cast<unsigned long long>(tbInstBase + tbInstSize));
    if (icacheEnabled) {
        fatal_if(icacheLineSize < frontendBurstBytes,
                 "I-cache line size must be at least the frontend burst size");
        fatal_if((icacheLineSize % sizeof(uint32_t)) != 0,
                 "I-cache line size must be a multiple of 4 bytes");
        fatal_if(icacheSize < icacheLineSize,
                 "I-cache size must be at least one line");
        fatal_if((icacheSize % icacheLineSize) != 0,
                 "I-cache size must be a multiple of line size");

        icacheNumLines = icacheSize / icacheLineSize;
        icache.resize(icacheNumLines);
        for (auto &line : icache) {
            line.bytes.resize(icacheLineSize, 0);
        }
    }
}

Port &
PipelineMiniCPU::getPort(const std::string &if_name, PortID idx)
{
    if (if_name == "inst_port") {
        return instPort;
    }
    if (if_name == "data_port") {
        return dataPort;
    }
    if (if_name == "veu_port") {
        return veuPort;
    }
    return ClockedObject::getPort(if_name, idx);
}

bool
PipelineMiniCPU::dutKuiMemoryEnabled() const
{
    return tbMemoryEnabled;
}

Addr
PipelineMiniCPU::icacheLineBase(Addr addr) const
{
    return (addr / icacheLineSize) * icacheLineSize;
}

bool
PipelineMiniCPU::icacheLookup(Addr addr, uint32_t &inst)
{
    if (!icacheEnabled || icacheNumLines == 0) {
        return false;
    }

    const Addr blockAddr = icacheLineBase(addr);
    const uint32_t index = (blockAddr / icacheLineSize) % icacheNumLines;
    const ICacheLine &line = icache[index];

    if (!line.valid || line.tag != blockAddr) {
        return false;
    }

    const uint32_t offset = addr - blockAddr;
    panic_if(offset + sizeof(uint32_t) > line.bytes.size(),
             "Instruction fetch crosses I-cache line boundary: addr=%#x",
             addr);

    inst = static_cast<uint32_t>(line.bytes[offset]) |
           (static_cast<uint32_t>(line.bytes[offset + 1]) << 8) |
           (static_cast<uint32_t>(line.bytes[offset + 2]) << 16) |
           (static_cast<uint32_t>(line.bytes[offset + 3]) << 24);
    return true;
}

bool
PipelineMiniCPU::icacheLookupBlock(Addr fetchAddr, FetchBlock &block)
{
    if (!icacheEnabled || icacheNumLines == 0) {
        return false;
    }

    const Addr blockAddr = (fetchAddr / frontendBurstBytes) * frontendBurstBytes;
    const Addr lineAddr = icacheLineBase(blockAddr);
    const uint32_t index = (lineAddr / icacheLineSize) % icacheNumLines;
    const ICacheLine &line = icache[index];

    if (!line.valid || line.tag != lineAddr) {
        return false;
    }

    const uint32_t offset = blockAddr - lineAddr;
    panic_if(offset + frontendBurstBytes > line.bytes.size(),
             "Instruction burst crosses I-cache line boundary: addr=%#x",
             blockAddr);

    block.fetchAddr = static_cast<uint32_t>(fetchAddr);
    block.blockAddr = static_cast<uint32_t>(blockAddr);
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t wordOffset = offset + i * sizeof(uint32_t);
        block.words[i] =
            static_cast<uint32_t>(line.bytes[wordOffset]) |
            (static_cast<uint32_t>(line.bytes[wordOffset + 1]) << 8) |
            (static_cast<uint32_t>(line.bytes[wordOffset + 2]) << 16) |
            (static_cast<uint32_t>(line.bytes[wordOffset + 3]) << 24);
    }

    return true;
}

void
PipelineMiniCPU::fillICacheLine(Addr blockAddr, const uint8_t *data,
                                unsigned size)
{
    if (!icacheEnabled || icacheNumLines == 0) {
        return;
    }

    const uint32_t index = (blockAddr / icacheLineSize) % icacheNumLines;
    ICacheLine &line = icache[index];
    line.valid = true;
    line.tag = blockAddr;
    std::fill(line.bytes.begin(), line.bytes.end(), 0);
    std::memcpy(line.bytes.data(), data,
                std::min<unsigned>(size, icacheLineSize));
}

bool
PipelineMiniCPU::fetchInstrFunctional(uint32_t addr, uint32_t &inst)
{
    if (dutKuiMemoryEnabled()) {
        inst = dutKuiMemory.readWord(addr);
        return true;
    }

    auto req = std::make_shared<Request>(
        addr, 4, Request::INST_FETCH, instRequestorId);
    auto pkt = new Packet(req, MemCmd::ReadReq);
    pkt->allocate();

    instPort.sendFunctional(pkt);
    inst = pkt->getLE<uint32_t>();

    delete pkt;
    return true;
}

bool
PipelineMiniCPU::requestInstrTiming(uint32_t addr)
{
    const Addr fetchAddr = addr;
    FetchBlock cachedBlock;
    if (icacheLookupBlock(fetchAddr, cachedBlock)) {
        ++icacheHitCount;
        core.acceptFetchedBlock(cachedBlock);
        return true;
    }

    if ((tbMemoryEnabled && tbInstOutstanding) ||
        (!tbMemoryEnabled && pendingInstFetch != nullptr)) {
        return false;
    }

    ++icacheMissCount;
    const Addr reqAddr = icacheEnabled ? icacheLineBase(fetchAddr) :
        (fetchAddr / frontendBurstBytes) * frontendBurstBytes;
    const unsigned fetchSize = icacheEnabled ? icacheLineSize :
        frontendBurstBytes;

    if (dutKuiMemoryEnabled()) {
        panic_if(fetchSize != 16,
                 "dut_kui IBus supports one 16-byte beat, got %u",
                 fetchSize);
        // Match Spirit's IBus pins and spirit_top_tb IMEM indexing: drive the
        // true fetch address, while the returned four-word block starts at
        // addr[31:2].
        pendingInstAddr = fetchAddr & ~Addr{0x3};
        pendingInstFetchAddr = fetchAddr;
        if (!dutKuiMemory.acceptIbus(
                {static_cast<uint32_t>(fetchAddr)})) {
            return false;
        }
        tbInstOutstanding = true;
        return true;
    }

    auto req = std::make_shared<Request>(
        reqAddr, fetchSize, Request::INST_FETCH, instRequestorId);
    auto pkt = new Packet(req, MemCmd::ReadReq);
    pkt->allocate();

    pendingInstAddr = reqAddr;
    pendingInstFetchAddr = fetchAddr;
    pendingInstFetch = pkt;
    instFetchRetry = false;

    if (instPort.sendTimingReq(pkt)) {
        pendingInstFetch = nullptr;
    } else {
        instFetchRetry = true;
    }

    return true;
}

void
PipelineMiniCPU::completeDutKuiFetch(
    const brs::DutKuiIbusResponse &response)
{
    panic_if(!tbInstOutstanding,
             "dut_kui IBus returned without an outstanding fetch");
    FetchBlock block;
    block.fetchAddr = static_cast<uint32_t>(pendingInstFetchAddr);
    block.blockAddr = static_cast<uint32_t>(pendingInstAddr);
    block.words = response.readData;
    core.acceptFetchedBlock(block);
    tbInstOutstanding = false;
    pendingInstAddr = 0;
    pendingInstFetchAddr = 0;
}

bool
PipelineMiniCPU::completeTimingFetch(PacketPtr pkt)
{
    panic_if(pkt->isError(), "Timing instruction fetch failed: %s",
             pkt->print());

    FetchBlock block;
    if (icacheEnabled) {
        fillICacheLine(pkt->getAddr(), pkt->getConstPtr<uint8_t>(),
                       pkt->getSize());
        const bool hit = icacheLookupBlock(pendingInstFetchAddr, block);
        panic_if(!hit, "I-cache line fill did not contain requested fetch %#x",
                 pendingInstFetchAddr);
        core.acceptFetchedBlock(block);
    } else {
        const uint8_t *data = pkt->getConstPtr<uint8_t>();
        block.fetchAddr = static_cast<uint32_t>(pendingInstFetchAddr);
        block.blockAddr = static_cast<uint32_t>(pkt->getAddr());
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned offset = i * sizeof(uint32_t);
            block.words[i] =
                static_cast<uint32_t>(data[offset]) |
                (static_cast<uint32_t>(data[offset + 1]) << 8) |
                (static_cast<uint32_t>(data[offset + 2]) << 16) |
                (static_cast<uint32_t>(data[offset + 3]) << 24);
        }
        core.acceptFetchedBlock(block);
    }

    pendingInstFetch = nullptr;
    instFetchRetry = false;
    pendingInstAddr = 0;
    pendingInstFetchAddr = 0;

    delete pkt;
    return true;
}

void
PipelineMiniCPU::retryInstFetch()
{
    if (!pendingInstFetch || !instFetchRetry) {
        return;
    }

    PacketPtr pkt = pendingInstFetch;
    if (instPort.sendTimingReq(pkt)) {
        pendingInstFetch = nullptr;
        instFetchRetry = false;
    }
}

bool
PipelineMiniCPU::requestDataTiming(uint32_t addr, unsigned size,
                                   bool isWrite, uint32_t writeData)
{
    if ((tbMemoryEnabled && tbDataOutstanding) ||
        (!tbMemoryEnabled && pendingDataReq != nullptr)) {
        return false;
    }

    if (dutKuiMemoryEnabled()) {
        panic_if(size != 1 && size != 2 && size != 4,
                 "Unsupported dut_kui data access size: %u", size);
        const unsigned byteInWord = addr & 0x3;
        panic_if(byteInWord + size > 4,
                 "dut_kui DBus access crosses a 32-bit word: addr=%#x size=%u",
                 addr, size);

        brs::DutKuiDbusRequest request;
        request.address = addr;
        if (isWrite) {
            request.writeStrobe = static_cast<uint8_t>(
                ((uint32_t{1} << size) - 1) << byteInWord);
            request.writeData = writeData << (byteInWord * 8);
        }
        if (!dutKuiMemory.acceptDbus(
                request, core.timingVeuOwnsSharedDmem())) {
            return false;
        }

        pendingDataAddr = addr;
        pendingDataSize = size;
        pendingDataIsWrite = isWrite;
        pendingDataWriteValue = writeData;
        tbDataOutstanding = true;
        return true;
    }

    // The RTL DBus always transfers one selected 32-bit word.  Subword
    // behavior is represented by four byte enables, not by changing the bus
    // request width, and addr[1:0] never makes a transfer cross into the next
    // word.  Keep the regular gem5 memory path identical to the TB path.
    const Addr requestAddr = addr & ~Addr{0x3};
    constexpr unsigned requestSize = 4;
    Request::Flags flags;
    auto req = std::make_shared<Request>(
        requestAddr, requestSize, flags, dataRequestorId);
    auto pkt = new Packet(req, isWrite ? MemCmd::WriteReq : MemCmd::ReadReq);
    pkt->allocate();

    if (isWrite) {
        const unsigned byteOffset = addr & 0x3u;
        uint32_t busData = writeData;
        uint8_t wordStrobe = 0;
        if (size == 1) {
            wordStrobe = uint8_t{1} << byteOffset;
            busData = (writeData & 0xffu) * 0x01010101u;
        } else if (size == 2) {
            wordStrobe = (uint8_t{3} << byteOffset) & 0xfu;
            const uint32_t half = writeData & 0xffffu;
            busData = half | (half << 16);
        } else if (size == 4) {
            wordStrobe = 0xfu;
        } else {
            panic("Unsupported data store size: %u", size);
        }
        req->setByteEnable({
            bool(wordStrobe & 0x1), bool(wordStrobe & 0x2),
            bool(wordStrobe & 0x4), bool(wordStrobe & 0x8)});
        pkt->setLE<uint32_t>(busData);
    }

    pendingDataAddr = addr;
    pendingDataSize = size;
    pendingDataIsWrite = isWrite;
    pendingDataWriteValue = writeData;
    pendingDataReq = pkt;
    dataReqRetry = false;

    if (dataPort.sendTimingReq(pkt)) {
        pendingDataReq = nullptr;
    } else {
        dataReqRetry = true;
    }

    return true;
}

void
PipelineMiniCPU::completeDutKuiData(
    const brs::DutKuiDbusResponse &response)
{
    panic_if(!tbDataOutstanding,
             "dut_kui DBus returned without an outstanding request");
    panic_if(response.isWrite != pendingDataIsWrite,
             "dut_kui DBus response type does not match outstanding request");

    uint32_t data = 0;
    if (!pendingDataIsWrite) {
        // stageEX::signOrZeroExtendLoad selects the byte/halfword using
        // the original address. Pass the complete word, as completeTimingData
        // does; selecting here as well silently zeroes some nonzero offsets.
        data = response.readData;
    }
    core.acceptDataResponse(static_cast<uint32_t>(pendingDataAddr),
                            data, pendingDataIsWrite);
    tbDataOutstanding = false;
    pendingDataAddr = 0;
    pendingDataSize = 0;
    pendingDataIsWrite = false;
    pendingDataWriteValue = 0;
}

bool
PipelineMiniCPU::completeTimingData(PacketPtr pkt)
{
    panic_if(pkt->isError(), "Timing data access failed: %s", pkt->print());

    uint32_t data = 0;
    if (!pendingDataIsWrite) {
        data = pkt->getLE<uint32_t>();
    }

    core.acceptDataResponse(static_cast<uint32_t>(pendingDataAddr),
                            data, pendingDataIsWrite);

    pendingDataReq = nullptr;
    dataReqRetry = false;
    pendingDataAddr = 0;
    pendingDataSize = 0;
    pendingDataIsWrite = false;
    pendingDataWriteValue = 0;

    delete pkt;
    return true;
}

void
PipelineMiniCPU::retryDataRequest()
{
    if (!pendingDataReq || !dataReqRetry) {
        return;
    }

    PacketPtr pkt = pendingDataReq;
    if (dataPort.sendTimingReq(pkt)) {
        pendingDataReq = nullptr;
        dataReqRetry = false;
    }
}

bool
PipelineMiniCPU::requestVeuTiming(
    const brs::TimingVeuMemoryRequest &request)
{
    if (dutKuiMemoryEnabled()) {
        fatal_if(request.address > 0xffffffffULL,
                 "dut_kui VEU request address exceeds 32 bits: %#llx",
                 static_cast<unsigned long long>(request.address));
        brs::DutKuiVeuRequest tbRequest;
        tbRequest.transactionId = request.transactionId;
        tbRequest.address = static_cast<uint32_t>(request.address);
        tbRequest.isWrite = request.isWrite;
        tbRequest.writeStrobe = request.writeStrobe;
        tbRequest.data = request.data;
        if (!dutKuiMemory.acceptVeu(tbRequest)) {
            core.noteVeuMemoryRetry();
            return false;
        }
        return true;
    }

    if (pendingVeuReq != nullptr) {
        return false;
    }

    Request::Flags flags;
    auto req = std::make_shared<Request>(
        request.address, brs::VeuVectorBytes, flags, veuRequestorId);
    if (request.isWrite) {
        std::vector<bool> byteEnable(brs::VeuVectorBytes, false);
        for (unsigned byte = 0; byte < brs::VeuVectorBytes; ++byte) {
            byteEnable[byte] = request.writeStrobe & (uint32_t{1} << byte);
        }
        req->setByteEnable(byteEnable);
    }
    auto pkt = new Packet(req, request.isWrite ? MemCmd::WriteReq :
                          MemCmd::ReadReq);
    pkt->allocate();
    pkt->pushSenderState(
        new VeuSenderState(request.transactionId, request.isWrite));

    if (request.isWrite) {
        std::memcpy(pkt->getPtr<uint8_t>(), request.data.data(),
                    brs::VeuVectorBytes);
    }

    pendingVeuReq = pkt;
    veuReqRetry = false;
    ++veuPacketsInFlight;

    if (veuPort.sendTimingReq(pkt)) {
        pendingVeuReq = nullptr;
    } else {
        veuReqRetry = true;
        core.noteVeuMemoryRetry();
    }

    return true;
}

bool
PipelineMiniCPU::completeTimingVeu(PacketPtr pkt)
{
    panic_if(pkt->isError(), "Timing VEU data access failed: %s",
             pkt->print());

    auto *senderState = dynamic_cast<VeuSenderState *>(pkt->senderState);
    panic_if(!senderState, "Timing VEU response has no sender state");
    pkt->popSenderState();

    if (senderState->isWrite) {
        core.acceptVeuMemoryWrite(senderState->transactionId);
    } else {
        std::array<uint8_t, brs::VeuVectorBytes> data = {};
        const uint8_t *bytes = pkt->getConstPtr<uint8_t>();
        std::copy(bytes, bytes + brs::VeuVectorBytes, data.begin());
        core.acceptVeuMemoryRead(senderState->transactionId, data);
    }

    panic_if(veuPacketsInFlight == 0,
             "Timing VEU response count underflow");
    --veuPacketsInFlight;

    delete senderState;
    delete pkt;
    return true;
}

void
PipelineMiniCPU::retryVeuRequest()
{
    if (!pendingVeuReq || !veuReqRetry) {
        return;
    }

    PacketPtr pkt = pendingVeuReq;
    if (veuPort.sendTimingReq(pkt)) {
        pendingVeuReq = nullptr;
        veuReqRetry = false;
    }
}

void
PipelineMiniCPU::preloadElf()
{
    std::unique_ptr<loader::ObjectFile> obj(loader::createObjectFile(elfFile));
    fatal_if(!obj, "Failed to load ELF file: %s", elfFile);

    fatal_if(obj->getArch() != loader::Riscv64 &&
             obj->getArch() != loader::Riscv32,
             "ELF file is not a RISC-V binary: %s", elfFile);

    auto image = obj->buildImage();
    fatal_if(!image.write(system->physProxy),
             "Failed to write ELF image to physical memory: %s", elfFile);

    const Addr start = obj->entryPoint();
    const Addr end = image.maxAddr();
    fatal_if(end <= start,
             "Invalid ELF image range for %s: start=%#x end=%#x",
             elfFile, start, end);

    core.requestTimingFetch = [this](uint32_t addr) {
        return requestInstrTiming(addr);
    };
    core.requestTimingData = [this](uint32_t addr, unsigned size,
                                    bool isWrite, uint32_t writeData) {
        return requestDataTiming(addr, size, isWrite, writeData);
    };
    core.reset(static_cast<uint32_t>(start), static_cast<uint32_t>(end));
}

void
PipelineMiniCPU::preloadProgramFunctional()
{
    if (tbMemoryEnabled) {
        preloadedProgramSize = preloadTbReadmemh32Image(
            programFile, textBase, tbInstSize);
        fatal_if(entryPoint < textBase ||
                 entryPoint >= textBase + preloadedProgramSize,
                 "Entry point %#llx is outside loaded instruction image "
                 "[%#llx, %#llx)",
                 static_cast<unsigned long long>(entryPoint),
                 static_cast<unsigned long long>(textBase),
                 static_cast<unsigned long long>(
                     textBase + preloadedProgramSize));
        core.requestTimingFetch = [this](uint32_t addr) {
            return requestInstrTiming(addr);
        };
        core.requestTimingData = [this](uint32_t addr, unsigned size,
                                        bool isWrite, uint32_t writeData) {
            return requestDataTiming(addr, size, isWrite, writeData);
        };
        core.reset(entryPoint, textBase + preloadedProgramSize);
        return;
    }

    ProgramImage img;
    if (!img.loadHexFile(programFile)) {
        fatal("Failed to load program hex: %s", programFile);
    }

    fatal_if(entryPoint < textBase ||
             entryPoint >= textBase + img.program_words * 4,
             "Entry point %#llx is outside loaded instruction image "
             "[%#llx, %#llx)",
             static_cast<unsigned long long>(entryPoint),
             static_cast<unsigned long long>(textBase),
             static_cast<unsigned long long>(
                 textBase + img.program_words * 4));

    for (uint32_t i = 0; i < img.program_words; ++i) {
        Addr addr = textBase + i * 4;
        auto req = std::make_shared<Request>(
            addr, 4, Request::INST_FETCH, instRequestorId);
        auto pkt = new Packet(req, MemCmd::WriteReq);
        pkt->allocate();
        pkt->setLE<uint32_t>(img.instr_mem[i]);
        instPort.sendFunctional(pkt);
        delete pkt;
    }

    core.requestTimingFetch = [this](uint32_t addr) {
        return requestInstrTiming(addr);
    };
    core.requestTimingData = [this](uint32_t addr, unsigned size,
                                    bool isWrite, uint32_t writeData) {
        return requestDataTiming(addr, size, isWrite, writeData);
    };
    core.reset(entryPoint, textBase + img.program_words * 4);
}

void
PipelineMiniCPU::usePreloadedProgram()
{
    fatal_if(preloadedProgramSize == 0,
             "preloaded_program_size must be non-zero when preloaded_program is enabled");
    fatal_if(tbBootRomFile.empty() && (entryPoint < textBase ||
             entryPoint >= textBase + preloadedProgramSize),
             "Entry point %#llx is outside loaded instruction image "
             "[%#llx, %#llx)",
             static_cast<unsigned long long>(entryPoint),
             static_cast<unsigned long long>(textBase),
             static_cast<unsigned long long>(textBase + preloadedProgramSize));

    core.requestTimingFetch = [this](uint32_t addr) {
        return requestInstrTiming(addr);
    };
    core.requestTimingData = [this](uint32_t addr, unsigned size,
                                    bool isWrite, uint32_t writeData) {
        return requestDataTiming(addr, size, isWrite, writeData);
    };
    core.reset(entryPoint, textBase + preloadedProgramSize);
}

void
PipelineMiniCPU::preloadDataFunctional()
{
    DataImage img;
    if (!img.loadHexFile(dmemHexFile)) {
        fatal("Failed to load DMEM hex file: %s", dmemHexFile);
    }

    const size_t totalBytes = img.data.size();
    if (tbMemoryEnabled) {
        fatal_if(totalBytes > tbDataStorageSize,
                 "RTL DMEM $readmemh image is %llu bytes, capacity is %llu",
                 static_cast<unsigned long long>(totalBytes),
                 static_cast<unsigned long long>(tbDataStorageSize));
    }
    for (size_t i = 0; i < totalBytes; ++i) {
        Addr addr = dmemBase + i;
        if (dutKuiMemoryEnabled()) {
            dutKuiMemory.writeByte(static_cast<uint32_t>(addr), img.data[i]);
            continue;
        }
        auto req = std::make_shared<Request>(
            addr, 1, 0, dataRequestorId);
        auto pkt = new Packet(req, MemCmd::WriteReq);
        pkt->allocate();
        pkt->setLE<uint8_t>(img.data[i]);
        dataPort.sendFunctional(pkt);
        delete pkt;
    }

    inform("preloadDataFunctional: wrote %llu bytes to DMEM at %#x from %s",
           static_cast<unsigned long long>(totalBytes), dmemBase, dmemHexFile);
}

Addr
PipelineMiniCPU::preloadTbRawImage(
    const std::string &path, Addr base, Addr capacity)
{
    std::ifstream input(path, std::ios::binary);
    fatal_if(!input.is_open(), "Failed to open RTL-testbench raw image: %s",
             path);

    Addr size = 0;
    char byte = 0;
    while (input.get(byte)) {
        fatal_if(size >= capacity,
                 "RTL-testbench raw image exceeds SRAM capacity (%llu bytes): %s",
                 static_cast<unsigned long long>(capacity), path);
        fatal_if(base + size > 0xffffffffULL,
                 "RTL-testbench raw image exceeds the 32-bit address bus: %s",
                 path);
        dutKuiMemory.writeByte(static_cast<uint32_t>(base + size),
                               static_cast<uint8_t>(byte));
        ++size;
    }
    fatal_if(!input.eof(), "Failed while reading RTL-testbench image: %s",
             path);

    inform("preloadTbRawImage: wrote %llu bytes at %#x from %s",
           static_cast<unsigned long long>(size), base, path);
    return size;
}

Addr
PipelineMiniCPU::preloadTbReadmemh32Image(
    const std::string &path, Addr base, Addr capacity)
{
    DataImage image;
    fatal_if(!image.loadReadmemh32File(path),
             "Failed to load RTL-testbench $readmemh image: %s", path);
    fatal_if(image.data.size() > capacity,
             "RTL-testbench $readmemh image is %llu bytes, SRAM capacity is %llu: %s",
             static_cast<unsigned long long>(image.data.size()),
             static_cast<unsigned long long>(capacity), path);

    for (size_t byte = 0; byte < image.data.size(); ++byte) {
        dutKuiMemory.writeByte(static_cast<uint32_t>(base + byte),
                               image.data[byte]);
    }
    inform("preloadTbReadmemh32Image: wrote %llu bytes at %#x from %s",
           static_cast<unsigned long long>(image.data.size()), base, path);
    return image.data.size();
}

void
PipelineMiniCPU::processDutKuiMemoryCycle(
    const brs::SauMemoryOutput &sau)
{
    const brs::DutKuiMemoryOutputs outputs = dutKuiMemory.evaluate();
    core.clockSauMemory(outputs.sau);
    // dut_kui maps sau_crossbar_done to external interrupt source bit 3.
    // Set the current CPU input pins before the closing edge; PipelineCore's
    // CSRU/IRCU input register samples them in clockOneCycle().
    const uint32_t externalIrq = configuredExternalIrq |
        (sau.crossbarDone ? (uint32_t{1} << 3) : 0);
    core.setInterruptInputs(
        externalIrq, configuredSoftwareIrq, configuredTimerIrq);

    // These registered memory outputs are already visible during the
    // pre-NBA phase represented by this tick.  Present them to the CPU/VEU
    // before combinational evaluation so the closing edge samples the same
    // pins as RTL.  Deferring them until after evaluateOneCycle() inserts an
    // extra, non-RTL response-to-request cycle at every memory boundary.
    if (outputs.ibus.valid) {
        completeDutKuiFetch(outputs.ibus);
    }
    if (outputs.veuRead.valid) {
        core.acceptVeuMemoryRead(outputs.veuRead.transactionId,
                                 outputs.veuRead.readData);
    }
    if (outputs.veuWrite.valid) {
        core.acceptVeuMemoryWrite(outputs.veuWrite.transactionId);
    }

    // The core updates both in evaluateOneCycle. Capture the values
    // sampled by the RTL before its rising-edge nonblocking assignments.
    const auto counterBefore = core.csr_mcycle;
    const auto pointerBefore = core.frontend.replacementIndex();
    core.evaluateOneCycle();
    const brs::DutKuiDbusRequest &dbus =
        dutKuiMemory.currentDbusRequest();
    const bool controllerStatusSeen =
        dutKuiMemory.dbusAcceptedThisTick() && dbus.isWrite() &&
        dbus.address == 0x4001e004u && (dbus.writeData & 0x6u);
    writeDutKuiCycleTrace(sau, outputs, counterBefore, pointerBefore);
    dutKuiMemory.clockEdge(core.timingVeuOwnsSharedDmem(), sau);

    // DBUS response is visible in this edge's canonical trace, but Spirit's
    // LSU samples it into pipeline state at the closing edge.  Make it
    // consumable by evaluateOneCycle() on the following edge.  IBus remains
    // above evaluateOneCycle(): its frontend combinational behavior is
    // independently verified against the RTL response-to-request spacing.
    if (outputs.dbus.valid) {
        completeDutKuiData(outputs.dbus);
    }
    core.clockOneCycle();
    tbControllerStatusSeen =
        tbControllerStatusSeen || controllerStatusSeen;
}

void
PipelineMiniCPU::writeDutKuiCycleTrace(
    const brs::SauMemoryOutput &sau,
    const brs::DutKuiMemoryOutputs &outputs,
    uint64_t counterBefore, unsigned pointerBefore)
{
    if (!cycleTrace.is_open() && !sauTrace.is_open()) {
        return;
    }

    const PipelineRetireEvent &retire = core.lastRetireEvent();
    const brs::HcRequest &hcRequest = core.getHcRequest();
    const brs::HcResponse &hcResponse = core.getHcResponse();
    const brs::DutKuiIbusRequest &ibus = dutKuiMemory.currentIbusRequest();
    const brs::DutKuiDbusRequest &dbus = dutKuiMemory.currentDbusRequest();
    const brs::DutKuiVeuRequest &veu = dutKuiMemory.currentVeuRequest();
    const bool ibusRequest = dutKuiMemory.ibusAcceptedThisTick();
    const bool dbusRequest = dutKuiMemory.dbusAcceptedThisTick();
    const bool dbusWrite = dbusRequest && dbus.isWrite();
    const bool dbusRead = dbusRequest && !dbus.isWrite();
    const bool controllerStatusWrite = dbusWrite &&
        dbus.address == 0x4001e004u;
    const bool done = controllerStatusWrite && (dbus.writeData & 0x2u);
    const bool error = controllerStatusWrite && (dbus.writeData & 0x4u);
    // evaluateOneCycle() describes the state sampled at the active edge that
    // will be committed by clockOneCycle().  PipelineCore::cycle is therefore
    // still N-1 while writing record N.
    const uint64_t traceEdge = core.getCycle() + 1;
    const unsigned stallMask = core.spiritExecuteStalled() ? 0x7u :
        ((core.stall_pc || core.stall_ifid) ? 0x3u : 0u);

    if (sauTrace.is_open()) {
        const auto feeder = timingSau.evaluateFeeder();
        const bool busy = timingSau.csrState().busy;
        const bool result = timingSau.evaluateSaFeeder().valid;
        if (ibusRequest || dbusRequest || hcRequest.hasTransaction() ||
            busy || sau.crossbarStart || sau.crossbarDone || sau.request.valid ||
            outputs.sau.valid || feeder.data_A_valid_o || feeder.data_B_valid_o ||
            result || (!tbBootRomFile.empty() && (outputs.ibus.valid ||
                outputs.dbus.valid || outputs.dmaRead || outputs.dmaWrite ||
                outputs.dmaDone))) {
            // Keep payloads in RTL bit order (lane zero in the low byte).
            auto beat = [&](const auto &bytes, bool valid) {
                if (!valid) {
                    sauTrace << '0';
                    return;
                }
                sauTrace << std::hex << std::setfill('0');
                for (auto i = bytes.rbegin(); i != bytes.rend(); ++i)
                    sauTrace << std::setw(2) << static_cast<unsigned>(*i);
                sauTrace << std::dec;
            };
            const auto master = static_cast<unsigned>(brs::DutKuiDataMaster::Sau);
            sauTrace << traceEdge << ',' << ibusRequest << ',' << ibus.address
                << ',' << dbusRequest << ',' << dbus.address << ','
                << static_cast<unsigned>(dbus.writeStrobe) << ',' << dbus.writeData
                << ',' << hcRequest.csrWrite << ',' << hcRequest.csrRead
                << ',' << hcResponse.valid << ',' << hcRequest.csrAddr
                << ',' << hcRequest.writeData << ',' << hcResponse.readData
                << ',' << sau.crossbarStart << ',' << sau.crossbarDone
                << ',' << busy << ',' << feeder.data_A_valid_o
                << ',' << feeder.data_B_valid_o << ',' << result
                << ',' << sau.request.valid << ',' << sau.request.address
                << ',' << sau.request.writeStrobe << ',' << outputs.sau.valid
                << ',' << outputs.masterAccepted[master]
                << ',' << outputs.masterDropped[master] << ',';
            beat(sau.request.writeData, sau.request.valid && sau.request.writeStrobe);
            sauTrace << ',';
            beat(outputs.sau.readData, outputs.sau.valid);
            sauTrace << ',' << counterBefore << ',' << pointerBefore
                << ',' << outputs.ibus.valid << ',';
            if (outputs.ibus.valid) {
                sauTrace << std::hex << std::setfill('0');
                for (auto it = outputs.ibus.readData.rbegin();
                     it != outputs.ibus.readData.rend(); ++it)
                    sauTrace << std::setw(8) << *it;
                sauTrace << std::dec;
            } else {
                sauTrace << '0';
            }
            sauTrace << ',' << outputs.dbus.valid << ',' << outputs.dbus.readData
                << ',' << outputs.dmaWrite << ',' << outputs.dmaLast
                << ',' << outputs.dmaDone << ',';
            beat(outputs.dmaData, outputs.dmaWrite);
            sauTrace << ',' << outputs.dmaRead << ',';
            beat(outputs.dmaReadData, outputs.dmaRead);
            sauTrace << '\n';
            if (controllerStatusWrite)
                sauTrace.flush();
        }
    }
    if (!cycleTrace.is_open())
        return;

    cycleTrace << "edge=" << traceEdge
        << " reset=0"
        << " phase=posedge-pre-nba"
        << " source=gem5"
        << " platform=rtl-dut-kui-tb"
        << " cpu_cycle=" << traceEdge
        << " converter_state_pre=" << std::dec
        << static_cast<unsigned>(dutKuiMemory.converterState())
        << " xbar_state_pre="
        << static_cast<unsigned>(dutKuiMemory.crossbarState())
        << " ibus_req=" << ibusRequest
        << " ibus_addr=0x" << std::hex << ibus.address
        << " ibus_re=" << std::dec << ibusRequest
        << " ibus_resp=" << std::dec << outputs.ibus.valid
        << " ibus_r0=0x" << std::hex << outputs.ibus.readData[0]
        << " ibus_r1=0x" << outputs.ibus.readData[1]
        << " ibus_r2=0x" << outputs.ibus.readData[2]
        << " ibus_r3=0x" << outputs.ibus.readData[3]
        << " dbus_req=" << std::dec << dbusRequest
        << " dbus_addr=0x" << std::hex << dbus.address
        << " dbus_re=" << std::dec << dbusRead
        << " dbus_we=" << dbusWrite
        << " dbus_wstrb=0x" << std::hex
        << static_cast<unsigned>(dbus.writeStrobe)
        << " dbus_wdata=0x" << dbus.writeData
        << " dbus_resp=" << std::dec << outputs.dbus.valid
        << " dbus_rdata=0x" << std::hex << outputs.dbus.readData
        << " veu_req=" << std::dec << dutKuiMemory.veuAcceptedThisTick()
        << " veu_addr=0x" << std::hex << veu.address
        << " veu_write=" << std::dec << veu.isWrite
        << " veu_rresp=" << outputs.veuRead.valid
        << " veu_wresp=" << outputs.veuWrite.valid
        << " hc_req=" << hcRequest.hasTransaction()
        << " hc_addr=0x" << std::hex << hcRequest.csrAddr
        << " hc_re=" << std::dec << hcRequest.csrRead
        << " hc_we=" << hcRequest.csrWrite
        << " hc_write_type=0x" << std::hex
        << static_cast<unsigned>(hcRequest.writeType)
        << " hc_wdata=0x" << hcRequest.writeData
        << " hc_vestart=0x" << hcRequest.veStart
        << " hc_target=" << static_cast<unsigned>(core.getHcTarget())
        << " hc_valid=" << std::dec << hcResponse.valid
        << " hc_rdata=0x" << std::hex << hcResponse.readData
        << " sau_sram_req=" << std::dec << sau.request.valid
        << " sau_sram_addr=0x" << std::hex << sau.request.address
        << " sau_sram_wstrb=0x" << sau.request.writeStrobe
        << " sau_xbar_start=" << std::dec << sau.crossbarStart
        << " sau_xbar_done=" << sau.crossbarDone
        << " sau_sram_resp=" << outputs.sau.valid
        << " sau_sram_accept="
        << outputs.masterAccepted[
            static_cast<uint8_t>(brs::DutKuiDataMaster::Sau)]
        << " sau_sram_drop="
        << outputs.masterDropped[
            static_cast<uint8_t>(brs::DutKuiDataMaster::Sau)]
        << " veu_sram_accept="
        << outputs.masterAccepted[
            static_cast<uint8_t>(brs::DutKuiDataMaster::Veu)]
        << " veu_sram_drop="
        << outputs.masterDropped[
            static_cast<uint8_t>(brs::DutKuiDataMaster::Veu)]
        << " xbar_same_bank_collision=" << outputs.sameBankCollision
        << " xbar_bank_req=0x" << std::hex
        << (static_cast<unsigned>(outputs.bankRequest[0]) |
            (static_cast<unsigned>(outputs.bankRequest[1]) << 1) |
            (static_cast<unsigned>(outputs.bankRequest[2]) << 2) |
            (static_cast<unsigned>(outputs.bankRequest[3]) << 3))
        << " sau_irq3=" << std::dec
        << ((configuredExternalIrq |
             (sau.crossbarDone ? (uint32_t{1} << 3) : 0)) >> 3 & 1u)
        << " retire=" << retire.valid
        << " retire_pc=0x" << std::hex << retire.pc
        << " retire_instr=0x" << retire.instr
        << " wb_we=" << std::dec << retire.regWrite
        << " wb_fp=" << retire.fpWrite
        << " wb_rd=" << static_cast<unsigned>(retire.rd)
        << " wb_data=0x" << std::hex << retire.data
        << " stall_mask=0x" << stallMask
        << " redirect=" << std::dec << core.redirect_pc
        << " redirect_target=0x" << std::hex << core.redirect_target
        << " grant=" << std::dec << hcResponse.valid
        << " set_btb_off=" << !core.branchPredictionEnabled()
        << " btb_match=" << core.ifid_cur.predicted
        << " predict_failed=" << core.predict_failed
        << " done=" << done
        << " done_value=0x" << std::hex
        << (done ? dbus.writeData : 0u)
        << " error=" << std::dec << error
        << " error_value=0x" << std::hex
        << (error ? dbus.writeData : 0u)
        << " stall_pc=" << std::dec << core.stall_pc
        << " stall_ifid=" << core.stall_ifid
        << " bubble_idex=" << core.bubble_idex
        << " stall_sau=" << core.sauStalled()
        << " stall_veu=" << core.veuStalled()
        << " stall_mdu=" << core.mduStalled()
        << " stall_lsu=" << core.lsuStalled()
        << " stall_fp=" << core.fpStalled()
        << '\n';
    cycleTrace.flush();
}

void
PipelineMiniCPU::startup()
{
    if (tbMemoryEnabled) {
        dutKuiMemory.reset();
        if (!sauTraceFile.empty()) {
            fatal_if(sauTraceFile == cycleTraceFile,
                     "SAU and cycle trace files must be distinct");
            sauTrace.open(simout.resolve(sauTraceFile));
            fatal_if(!sauTrace.is_open(), "Cannot open SAU trace %s", sauTraceFile);
            sauTrace << "edge,ibus_req,ibus_addr,dbus_req,dbus_addr,dbus_wstrb,"
                "dbus_wdata,csr_we,csr_re,csr_ready,csr_addr,csr_wdata,csr_rdata,"
                "start,done,busy,a_valid,b_valid,result,request,addr,strobe,"
                "response,accepted,dropped,wdata_hex,rdata_hex,r_mcycle,r_write_pointer,"
                "ibus_in_resp,ibus_data_hex,dbus_in_resp,dbus_in_rdata,"
                "dma_write,dma_wlast,idma_stream_done_event,dma_data_hex,"
                "dma_read,dma_read_hex\n";
        }
        if (!cycleTraceFile.empty()) {
            cycleTrace.open(simout.resolve(cycleTraceFile),
                            std::ios::out | std::ios::trunc);
            fatal_if(!cycleTrace.is_open(),
                     "Failed to open cycle trace file: %s",
                     cycleTraceFile);
            cycleTrace << "# brs-cycle-trace-v3 source=gem5 "
                       << "sampling=posedge-pre-nba "
                       << "platform=rtl-dut-kui-tb "
                       << "predictor_present=1 btb_enabled=" << core.branchPredictionEnabled() << " "
                       << "reset_edges_excluded=" << resetCyclesRemaining
                       << '\n';
            cycleTrace.flush();
        }
        if (!tbBootRomFile.empty()) {
            preloadTbRawImage(tbBootRomFile, 0, 4096);
            preloadTbRawImage(tbImemImageFile, 0x60000000, tbInstSize);
            preloadTbRawImage(tbDmemImageFile, 0x60010000, tbDataStorageSize);
            preloadedProgramSize = tbInstSize;
        } else if (!tbImemImageFile.empty()) {
            preloadedProgramSize = preloadTbRawImage(
                tbImemImageFile, tbInstBase, tbInstSize);
        }
        if (tbBootRomFile.empty() && !tbDmemImageFile.empty()) {
            preloadTbRawImage(
                tbDmemImageFile, tbDataBase, tbDataStorageSize);
        }
    }

    if (!elfFile.empty()) {
        preloadElf();
    } else if (!programFile.empty()) {
        preloadProgramFunctional();
    } else if (preloadedProgram) {
        usePreloadedProgram();
    }

    if (!dmemHexFile.empty()) {
        preloadDataFunctional();
    }

    // Raw images skip the boot ROM. Its branch addresses cannot hit in
    // the app, but its ring position matters when a branch has two targets.
    if (tbMemoryEnabled && tbBootRomFile.empty()) {
        fatal_if(bootBtbIndex >= 4, "Invalid initial BTB index");
        core.frontend.setReplacementIndex(bootBtbIndex);
        if (bootMcycle) {
            // IFU/PFU take two active edges before the first fetch.
            fatal_if(bootMcycle < 2, "Boot mcycle precedes PFU startup");
            core.csr_mcycle = bootMcycle - 2;
            core.csr_mcountinhibit_cycle = false;
        }
    }
    schedule(tickEvent, clockEdge(Cycles(1)));
}

void
PipelineMiniCPU::processTick()
{
    ++elapsedClockEdges;

    // Reset edges advance gem5 time but do not advance PipelineCore::cycle.
    // The first active CPU edge follows the configured reset interval.
    if (resetCyclesRemaining > 0) {
        --resetCyclesRemaining;
        if (tbMemoryEnabled && elapsedClockEdges >= maxCycles) {
            exitSimLoop("dut_kui RTL testbench timeout");
            return;
        }
        schedule(tickEvent, clockEdge(Cycles(1)));
        return;
    }

    const brs::SauMemoryOutput sauMemory = dutKuiMemoryEnabled() ?
        core.evaluateSauMemory() : brs::SauMemoryOutput{};
    if (dutKuiMemoryEnabled()) {
        processDutKuiMemoryCycle(sauMemory);
    } else {
        core.stepOneCycle();
    }

    pipeStats.cycle_count = core.getCycle();
    pipeStats.retired_inst_count = core.getRetiredInstCount();
    pipeStats.forward_count = core.getForwardCount();
    pipeStats.stall_count = core.getStallCount();
    pipeStats.flush_count = core.getFlushCount();
    pipeStats.icache_hit_count = icacheHitCount;
    pipeStats.icache_miss_count = icacheMissCount;
    pipeStats.ibus_req_count = core.getIbusReqCount();
    pipeStats.fetch_fifo_flush_count = core.getFetchFifoFlushCount();
    pipeStats.aligned_instr_count = core.getAlignedInstrCount();
    pipeStats.veu_issue_count = core.getVeuIssueCount();
    pipeStats.veu_complete_count = core.getVeuCompleteCount();
    pipeStats.veu_csr_handshake_cycles = core.getVeuCsrHandshakeCycles();
    pipeStats.rv_dmem_blocked_by_veu_cycles =
        core.getRvDmemBlockedByVeuCycles();
    pipeStats.veu_operation_start_count =
        core.getTimingVeuOperationStarts();
    pipeStats.veu_operation_complete_count =
        core.getTimingVeuOperationCompletes();
    pipeStats.veu_busy_cycles = core.getTimingVeuBusyCycles();
    pipeStats.veu_load_wait_cycles = core.getTimingVeuLoadWaitCycles();
    pipeStats.veu_execute_cycles = core.getTimingVeuExecuteCycles();
    pipeStats.veu_store_wait_cycles = core.getTimingVeuStoreWaitCycles();
    pipeStats.veu_chunks = core.getTimingVeuChunks();
    pipeStats.veu_memory_reads = core.getTimingVeuMemoryReads();
    pipeStats.veu_memory_writes = core.getTimingVeuMemoryWrites();
    pipeStats.veu_status_active_cycles =
        core.timingVeu.statusActiveCycleCount();
    pipeStats.veu_lock_active_cycles =
        core.timingVeu.lockActiveCycleCount();
    pipeStats.veu_current_outstanding_reads =
        core.timingVeu.currentOutstandingReadCount();
    pipeStats.veu_max_outstanding_reads =
        core.timingVeu.maxOutstandingReadCount();
    pipeStats.veu_fifo1_max_occupancy = core.timingVeu.fifoMaxOccupancy(0);
    pipeStats.veu_fifo2_max_occupancy = core.timingVeu.fifoMaxOccupancy(1);
    pipeStats.veu_fifo3_max_occupancy = core.timingVeu.fifoMaxOccupancy(2);
    pipeStats.veu_fifo_empty_stalls = core.timingVeu.fifoEmptyStallCount();
    pipeStats.veu_fifo_full_stalls = core.timingVeu.fifoFullStallCount();
    pipeStats.veu_vfu_accepted = core.timingVeu.vfuAcceptedCount();
    pipeStats.veu_vfu_completed = core.timingVeu.vfuCompletedCount();
    pipeStats.veu_vfu_max_in_flight = core.timingVeu.maxVfuInFlightCount();
    pipeStats.veu_vfu_ii_stalls = core.timingVeu.vfuIIStallCount();
    pipeStats.veu_vsu_queue_stalls = core.timingVeu.vsuQueueStallCount();
    pipeStats.veu_store_priority_cycles = core.timingVeu.storePriorityCount();
    pipeStats.veu_reads_blocked_by_store = core.timingVeu.readBlockedByStoreCount();
    pipeStats.veu_masked_writes = core.timingVeu.maskedWriteCount();
    pipeStats.veu_zero_mask_skipped_writes =
        core.timingVeu.zeroMaskSkippedWriteCount();
    pipeStats.veu_retries = core.timingVeu.retryCount();
    pipeStats.veu_unexpected_responses = core.timingVeu.unexpectedResponseCount();
    pipeStats.veu_profile_hits = core.timingVeu.profileHitCount();
    pipeStats.veu_profile_misses = core.timingVeu.profileMissCount();
    pipeStats.veu_profile_fallbacks = core.timingVeu.profileFallbackCount();
    pipeStats.veu_timing_rtl_sim_uses =
        core.timingVeu.rtlSimTimingUseCount();
    pipeStats.veu_timing_legacy_uses =
        core.timingVeu.legacyTimingUseCount();
    pipeStats.veu_timing_default_uses =
        core.timingVeu.defaultTimingUseCount();
    pipeStats.veu_control_timing_rtl_sim_uses =
        core.timingVeu.rtlSimControlTimingUseCount();
    pipeStats.veu_control_timing_default_uses =
        core.timingVeu.defaultControlTimingUseCount();
    pipeStats.veu_zero_length_noops = core.timingVeu.zeroLengthNoopCount();
    pipeStats.veu_illegal_operations = core.timingVeu.illegalOperationCount();

    std::cout
        << "[PipelineMiniCPU] cycle=" << core.getCycle()
        << " pc=0x" << std::hex << core.getPC() << std::dec
        << " IFID=" << core.ifidValid()
        << " IDEX=" << core.idexValid()
        << " EXMEM=" << core.exmemValid()
        << " MEMWB=" << core.memwbValid()
        << " x1=" << core.getReg(1)
        << " x2=" << core.getReg(2)
        << " x3=" << core.getReg(3)
        << " x4=" << core.getReg(4)
        << " retiredInst=" << core.getRetiredInstCount()
        << " stall=" << core.getStallCount()
        << " fwd=" << core.getForwardCount()
        << " flush=" << core.getFlushCount()
        << " icHit=" << icacheHitCount
        << " icMiss=" << icacheMissCount
        << " ibusReq=" << core.getIbusReqCount()
        << " align=" << core.getAlignedInstrCount()
        << std::endl;

    if (tbMemoryEnabled && tbControllerStatusSeen) {
        exitSimLoop("dut_kui controller status reported");
        return;
    }

    if (core.done() && pendingVeuReq == nullptr &&
        veuPacketsInFlight == 0 && core.timingVeu.quiescent()) {
        exitSimLoop("PipelineMiniCPU completed test");
        return;
    }

    const uint64_t timeoutCycles = tbMemoryEnabled ?
        elapsedClockEdges : core.getCycle();
    if (timeoutCycles >= maxCycles) {
        exitSimLoop(tbMemoryEnabled ?
            "RTL testbench timeout" :
            "PipelineMiniCPU hit max_cycles");
        return;
    }

    schedule(tickEvent, clockEdge(Cycles(1)));
}

} // namespace gem5
