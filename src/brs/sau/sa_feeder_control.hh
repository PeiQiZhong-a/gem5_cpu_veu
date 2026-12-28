#ifndef __BRS_SAU_SA_FEEDER_CONTROL_HH__
#define __BRS_SAU_SA_FEEDER_CONTROL_HH__

namespace gem5
{
namespace brs
{

// 物理输入 bank 的准入按当前就绪状态和所有权判断，
// 无须检查帧标签的奇偶性。T1 分配给高字节输出后，
// 暂停其输入准入。物理输入 bank 只有两个。
constexpr int chooseWideInputBank(bool free0, bool free1, bool reserve1)
{
    return free0 ? 0 : (free1 && !reserve1 ? 1 : -1);
}

// 输入 bank 仲裁遵循 sa_feeder.sv 264-390 行。
// RTL 中未接通的高字节输出写入路径不在此处建模。
struct SaInputBankState
{
    bool outputBank = false, loadedBank = false, executing = false;
};

struct SaInputBankInput
{
    bool ready0 = false, ready1 = false, full0 = false, full1 = false;
    bool loadRequest = false, readRequest = false, execute = false;
    bool pureOutput = false, shift = false, rowScoreValid = false;
};

struct SaInputBankSignals
{
    bool select0 = false, select1 = false, write0 = false, write1 = false;
    bool read0 = false, read1 = false, phaseStart = false, bankSelect = false;
    SaInputBankState next{};
};

inline SaInputBankSignals evaluateSaInputBanks(const SaInputBankState &current,
                                               const SaInputBankInput &input)
{
    SaInputBankSignals signals{};
    const bool request = input.loadRequest && !input.pureOutput;
    signals.write0 = request && input.ready0;
    signals.write1 =
        request && !signals.write0 && input.ready1 && !(input.shift && input.rowScoreValid);

    signals.phaseStart = input.execute && !current.executing;
    signals.bankSelect = signals.phaseStart ? current.loadedBank : current.outputBank;
    signals.select0 = input.full0 && (!input.full1 || !signals.bankSelect);
    signals.select1 = input.full1 && (!input.full0 || signals.bankSelect);

    const bool read_enabled = input.readRequest && input.execute;
    signals.read0 =
        (signals.select0 && read_enabled) ||
        (read_enabled && signals.phaseStart && input.full0 && input.full1 &&
         signals.bankSelect) ||
        (!input.execute && signals.write1 && input.full0);
    signals.read1 =
        (signals.select1 && read_enabled) ||
        (read_enabled && signals.phaseStart && input.full0 && input.full1 &&
         !signals.bankSelect) ||
        (!input.execute && signals.write0 && input.full1);

    signals.next = current;
    signals.next.executing = input.execute;
    if (signals.write0)
        signals.next.loadedBank = false;
    else if (signals.write1)
        signals.next.loadedBank = true;

    if (signals.phaseStart)
        signals.next.outputBank = current.loadedBank;
    else if (input.full0 && !input.full1)
        signals.next.outputBank = false;
    else if (input.full1 && !input.full0)
        signals.next.outputBank = true;

    return signals;
}

// 参见 sa_feeder.sv 484-496、510-516 行。FFLARNC 清零优先。
struct SaOutputState
{
    bool storageD = false, pending = false, serial = false, resultReady = false;
};

struct SaOutputInput
{
    bool storageReady = false, t2Ready = false, t2Full = false, t2Last = false;
    bool calcFinish = false, allow = true;
};

struct SaOutputSignals
{
    bool start = false, read = false, resultLast = false, resultValidGate = false;
    SaOutputState next{};
};

inline SaOutputSignals evaluateSaOutput(const SaOutputState &current,
                                        const SaOutputInput &input)
{
    SaOutputSignals signals{};
    const bool storage_ready_rise = !current.storageD && input.storageReady;
    signals.resultValidGate = current.resultReady;
    signals.resultLast = current.resultReady && input.t2Last;
    // allow 是模型用于检查偏置可用性和 RETAIN 模式的条件，无对应 RTL 引脚。
    signals.start = (storage_ready_rise || current.pending) && input.t2Ready &&
                    !current.serial && input.allow;
    signals.read = current.serial && !signals.resultLast && input.t2Full;

    signals.next = current;
    signals.next.storageD = input.storageReady;
    if (signals.start)
        signals.next.pending = false;
    else if (storage_ready_rise)
        signals.next.pending = true;
    if (signals.resultLast) {
        signals.next.serial = false;
        signals.next.resultReady = false;
    }
    else {
        if (signals.start)
            signals.next.serial = true;
        if (input.calcFinish || signals.start)
            signals.next.resultReady = true;
    }

    return signals;
}

enum class SaUpdateState {
    First,
    PingPong,
    Last
};

struct SaUpdateSignals
{
    SaUpdateState next;
    bool finished;
};

// 参见 sa_feeder.sv 630-676 行。调用方采样沿前状态和沿前的输出 Last。
inline SaUpdateSignals evaluateSaUpdate(SaUpdateState current,
                                        bool currentInsOut,
                                        bool retain_accumulators,
                                        bool serializeConv,
                                        bool executeDone,
                                        bool resultLast)
{
    switch (current) {
        case SaUpdateState::First:
            return {!currentInsOut && executeDone && !retain_accumulators
                        ? SaUpdateState::PingPong
                        : SaUpdateState::First,
                    (currentInsOut || serializeConv) ? resultLast : executeDone};

        case SaUpdateState::PingPong:
            return {currentInsOut ? SaUpdateState::Last : SaUpdateState::PingPong,
                    !currentInsOut && resultLast};

        case SaUpdateState::Last:
            return {resultLast ? SaUpdateState::First : SaUpdateState::Last, resultLast};
    }

    return {SaUpdateState::First, false};
}

}
}

#endif
