#include "brs/veu/dual_timing_veu.hh"
#include <cassert>
#include <iostream>
#include <map>

using namespace gem5::brs;
int main()
{
    unsigned passed=0;
    for (bool multiply : {false,true}) for (unsigned cores : {1u,2u})
    for (unsigned layout : {0u,1u,2u}) {
        std::map<uint32_t,uint8_t> mem, expected;
        VeuTimingConfig cfg;
        cfg.executeLatency=multiply?3:1; cfg.executeII=2;
        DualTimingVeu dut(cores,cfg,
            [&](uint32_t address) { return mem.at(address); },
            [&](uint32_t address,uint8_t value) { mem[address]=value; },"");
        auto csr=[&](uint16_t address,uint32_t value) {
            VeuRequest req;
            req.csrAddr=address; req.csrWrite=true; req.writeData=value;
            dut.clock(req); assert(dut.evaluate().valid);
            dut.clock({}); dut.clock({});
        };
        std::array<uint32_t,2> a{},b{},y{};
        unsigned q=128, n=q/cores;
        for (unsigned c=0;c<cores;c++) {
            uint32_t base=layout==2?0x20018000+c*0x8000:0x20010000;
            unsigned offset=layout==2?0:c*n*16;
            a[c]=base+offset; b[c]=base+0x2000+offset;
            y[c]=layout==1?0x20018000+offset:base+0x4000+offset;
            for (unsigned i=0;i<n*16;i++) {
                uint8_t av=i%13+1,bv=i%9+1;
                mem[a[c]+i]=av;mem[b[c]+i]=bv;mem[y[c]+i]=0xa5;
                expected[y[c]+i]=multiply?av*bv:av+bv;
            }
            csr(0x108,c); csr(0x104,0); csr(0x105,n*128);
            csr(0x106,65535); csr(0x103,y[c]);
            VeuRequest read;
            read.csrAddr=0x103; read.csrRead=true;
            dut.clock(read); assert(dut.evaluate().valid);
            assert(dut.evaluate().readData==y[c]);
            dut.clock({});dut.clock({});
        }
        for (unsigned c=0;c<cores;c++) {
            csr(0x108,c);
            VeuRequest start;
            start.csrAddr=0x101;start.csrWrite=true;start.csrRead=true;
            start.writeType=3;start.veStart=multiply?(1u<<20):1;
            start.writeData=packVeuOperands(a[c],b[c]);
            dut.clock(start);assert(dut.evaluate().valid);
            dut.clock({});dut.clock({});
        }
        unsigned timeout=0;
        while (dut.busy() && ++timeout<10000) dut.clock({});
        assert(timeout<10000);
        for (unsigned c=0;c<cores;c++) {
            assert(dut.units[c].startedOperationCount()==1);
            assert(dut.units[c].completedOperationCount()==1);
            assert(dut.units[c].memoryReadCount()==n*2);
            assert(dut.units[c].memoryWriteCount()==n);
            assert(dut.units[c].unexpectedResponseCount()==0);
        }
        for (const auto &entry : expected) assert(mem.at(entry.first)==entry.second);
        ++passed;
    }
    std::cout<<passed<<" dual endpoint cases PASS\n";
}
