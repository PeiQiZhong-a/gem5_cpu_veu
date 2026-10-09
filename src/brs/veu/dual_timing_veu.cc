#include "brs/veu/dual_timing_veu.hh"
#include <stdexcept>

namespace gem5 { namespace brs {
DualTimingVeu::DualTimingVeu(unsigned count, const VeuTimingConfig &config,
    ReadByte read, WriteByte write, const std::string &trace)
    : unitCount(count), readByte(std::move(read)), writeByte(std::move(write))
{
    if (count<1 || count>2) throw std::runtime_error("VEU count must be 1 or 2");
    if (!trace.empty()) {
        fabricTrace.open(trace+".fabric.csv");
        if (!fabricTrace) throw std::runtime_error("cannot open dual fabric trace");
        fabricTrace<<"cycle,event,core,bank,transaction,address,write,grant\n";
    }
    for (unsigned c=0;c<count;c++) {
        auto cfg=config;
        cfg.twoPhaseMemory=true;
        cfg.elasticCompletion=true;
        cfg.resultCapacity=8;
        cfg.maxOutstandingReads=3;
        cfg.finishCycles=3;
        cfg.cycleTracePath=trace.empty()?"":trace+".core"+std::to_string(c)+".csv";
        units[c].configure(cfg);
        units[c].setMemoryRequestCallback([this,c](const auto &request) {
            pending.push_back({c,request,cycle+1});
            return true;
        });
    }
    reset();
}
void DualTimingVeu::reset()
{
    selected=responseCore=0; selectorResponse=false; selectorData=0;
    cycle=0; owner={}; denied={}; pending.clear();
    for (unsigned c=0;c<unitCount;c++) units[c].reset();
}
bool DualTimingVeu::busy() const
{
    for (unsigned c=0;c<unitCount;c++)
        if (units[c].operationBusy()) return true;
    return !pending.empty();
}
VeuResponse DualTimingVeu::evaluate() const
{
    return selectorResponse ? VeuResponse{true,selectorData} : units[responseCore].evaluate();
}
int DualTimingVeu::bank(uint64_t address) const
{
    if (address<0x20010000 || address+16>0x20028000 || (address&15))
        throw std::runtime_error("dual VEU address outside aligned three-bank SRAM");
    return (address-0x20010000)/0x8000;
}
void DualTimingVeu::clock(const VeuRequest &request)
{
    ++cycle;
    selectorResponse=false;
    std::array<VeuRequest,2> csrRequests{};
    if (request.hasTransaction()) {
        if (request.csrAddr==0x108) {
            selectorData=selected;
            if (request.csrWrite) {
                auto target=unpackVeuOperand1(request.writeData);
                if (target>=unitCount) throw std::runtime_error("invalid VEU selector");
                selected=target;
            }
            selectorResponse=true;
        } else {
            responseCore=selected;
            csrRequests[selected]=request;
        }
    }
    for (unsigned c=0;c<unitCount;c++) {
        auto starts=units[c].startedOperationCount();
        auto finishes=units[c].completedOperationCount();
        units[c].clock(csrRequests[c]);
        if (fabricTrace && units[c].startedOperationCount()!=starts)
            fabricTrace<<cycle<<",start,"<<c<<",-1,0,0,0,0\n";
        if (fabricTrace && units[c].completedOperationCount()!=finishes)
            fabricTrace<<cycle<<",done,"<<c<<",-1,0,0,0,0\n";
    }
    // Deliver registered SRAM completions after the core edge, so FIFO return
    // state cannot consume data at the same edge it physically returns.
    for (auto it=pending.begin();it!=pending.end();) {
        if (it->due>cycle) { ++it; continue; }
        auto &r=it->request;
        if (r.isWrite) {
            for (unsigned b=0;b<16;b++)
                if (r.writeStrobe&(1u<<b)) writeByte(r.address+b,r.data[b]);
            units[it->core].completeMemoryWrite(r.transactionId);
        } else {
            VeuVector data{};
            for (unsigned b=0;b<16;b++) data[b]=readByte(r.address+b);
            units[it->core].completeMemoryRead(r.transactionId,data);
        }
        if (fabricTrace) fabricTrace<<cycle<<",commit,"<<it->core<<','<<bank(r.address)
            <<','<<r.transactionId<<','<<r.address<<','<<r.isWrite<<",1\n";
        it=pending.erase(it);
    }
    std::array<std::optional<TimingVeuMemoryRequest>,2> req{};
    std::array<bool,2> grant{};
    for (unsigned c=0;c<unitCount;c++) {
        req[c]=units[c].presentedMemory();
        if (denied[c] && (!req[c] || req[c]->transactionId!=denied[c]->transactionId ||
            req[c]->address!=denied[c]->address || req[c]->data!=denied[c]->data ||
            req[c]->writeStrobe!=denied[c]->writeStrobe))
            throw std::runtime_error("denied VEU request changed");
        if (req[c]) bank(req[c]->address);
    }
    for (int b=0;b<3;b++) {
        bool a=req[0] && bank(req[0]->address)==b;
        bool d=req[1] && bank(req[1]->address)==b;
        int winner=a&&d?owner[b]:a?0:d?1:-1;
        if (winner>=0) { grant[winner]=true; owner[b]=1-winner; }
    }
    for (unsigned c=0;c<unitCount;c++) {
        if (req[c] && fabricTrace) fabricTrace<<cycle<<",request,"<<c<<','<<bank(req[c]->address)
            <<','<<req[c]->transactionId<<','<<req[c]->address<<','<<req[c]->isWrite<<','<<grant[c]<<'\n';
        denied[c]=req[c]&&!grant[c]?req[c]:std::nullopt;
        units[c].resolveMemory(grant[c]);
    }
    if (fabricTrace) fabricTrace.flush();
}
} }
