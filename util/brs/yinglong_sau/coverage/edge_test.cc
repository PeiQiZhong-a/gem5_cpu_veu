// Test-only access to internal registers. The production build is unchanged.
#include "Vedge_tb.h"
#include "brs/sau/sa_row.hh"
#include "brs/sau/scheduler.hh"

#include <array>
#include <iostream>
#include <stdexcept>

using namespace gem5::brs;

namespace
{
void check(bool ok, const char *what)
{
    if (!ok)
        throw std::runtime_error(what);
}

class Bench
{
  public:
    Vedge_tb dut;
    Scheduler scheduler;
    SchedulerInput input{};

    void tick()
    {
        dut.clk = 0;
        dut.eval();
        dut.clk = 1;
        dut.eval();
        dut.clk = 0;
        dut.eval();
    }

    void reset(unsigned flows = 1, unsigned ins = 1)
    {
        input = {};
        input.reuse_mode_i = input.trans_mode_i = input.sa_flowmode_i = 1;
        input.flow_times_i = dut.flows = flows;
        input.ins_times_i = dut.ins = ins;
        dut.start = dut.last = dut.reg_done = dut.upd = dut.wr = 0;
        dut.seed_loop = dut.token0 = dut.direct_tokens = dut.finish = 0;
        dut.rst_n = 0;
        tick();
        dut.rst_n = 1;
        dut.eval();
        scheduler.reset();
    }

    void checkControl() const
    {
        auto &s = scheduler.schedulerState();
        check(unsigned(s.cur_state) == dut.core &&
              unsigned(s.cur_ins_state) == dut.instruction &&
              s.flow_times_cnt == dut.count &&
              s.crossbar_done == bool(dut.done), "scheduler state mismatch");
    }

    void clockControl()
    {
        dut.start = input.start;
        dut.reg_done = input.register_load_done_flag;
        dut.upd = input.update_finished;
        dut.wr = input.write_finished;
        dut.last = input.load_done_flag;
        dut.flows = input.flow_times_i;
        dut.eval();
        checkControl();
        tick();
        scheduler.clock(input);
        checkControl();
    }

    void checkInjected()
    {
        reset();
        // 05 cannot be reached from reset. Seed only the instruction FSM,
        // not the state under test or its next state.
        dut.seed_loop = 1;
        scheduler.current.cur_ins_state = ins_state_e::INS_LOOP;
        dut.eval();
        check(dut.core == 0 && dut.instruction == 2, "05 seed");
        clockControl();
        check(dut.core == 5, "05 target");
        std::cout << "INJECTED 05 IDLE -> REUSE_LOAD, INS_LOOP seed MATCH\n";

        // 15: change an input *after* FIRST_LOAD. This intentionally violates
        // the stable CSR requirement and must never count as CPU coverage.
        reset();
        for (int e = 0; e < 100 && dut.core != 1; ++e) {
            input.start = e == 0;
            input.register_load_done_flag = dut.core == 2;
            input.load_done_flag = dut.core == 5;
            clockControl();
        }
        check(dut.core == 1 && dut.instruction == 1, "15 source");
        input.load_done_flag = false;
        clockControl();
        input.flow_times_i = 2;
        input.load_done_flag = true;
        clockControl();
        check(dut.core == 5, "15 target");
        std::cout << "INJECTED 15 FIRST_LOAD -> REUSE_LOAD, flow count 1 -> 2 MATCH\n";
    }

    void checkStable()
    {
        unsigned count = 0, viaFirst = 0, out = 0;
        for (int flows = 1; flows <= 63; ++flows) {
            for (int ins = 1; ins <= 8; ++ins) {
                reset(flows, ins);
                for (int e = 0; e < 5000 && !dut.done; ++e) {
                    unsigned prev = dut.core;
                    input.start = e == 0;
                    input.register_load_done_flag = prev == 2;
                    input.load_done_flag = (prev == 5 || prev == 1 || prev == 4) &&
                                           e % 3 == 0;
                    input.update_finished = prev == 6;
                    input.write_finished = prev == 7;
                    clockControl();
                    check(!((prev == 0 || prev == 1) && dut.core == 5),
                          "unexpected 05 or 15 in stable sweep");
                    viaFirst += prev == 5 && dut.core == 1;
                    out += prev == 1 && dut.core == 6;
                }
                check(dut.done, "scheduler timeout");
                ++count;
            }
        }
        check(viaFirst > 0 && viaFirst == out, "FIRST_LOAD accounting");
        std::cout << "STABLE ATBD A-reuse " << count << " configurations, "
                  << viaFirst << " FIRST_LOAD -> D_OUT, 05/15 absent MATCH\n";
    }

    void checkRows(bool direct, int lag)
    {
        reset();
        std::array<SaRow, 8> rows{};
        for (auto &row : rows)
            row.reset();
        dut.direct_tokens = direct;
        unsigned entered = 0, waited = 0, finished = 0;
        int topFinish = -1;
        for (int e = 0; e < 80; ++e) {
            dut.finish = e >= 1 && e <= 8 ? 1u << (e - 1) : 0;
            if (dut.final_done & 1)
                topFinish = e;
            dut.token0 = topFinish >= 0 && e == topFinish + lag;
            dut.eval();
            bool token = dut.token0;
            unsigned before = dut.states;
            unsigned done = dut.final_done;
            for (unsigned i = 0; i < rows.size(); ++i) {
                auto &row = rows[i];
                auto out = row.evaluate();
                check(unsigned(row.state) == ((before >> (2*i)) & 3) &&
                      out.osValid == bool(done & (1u << i)) &&
                      out.streamValid == bool(dut.stream & (1u << i)) &&
                      out.token == bool(dut.token_out & (1u << i)), "row mismatch");
                SaRowInput in{};
                in.peWstrb = ~0u;
                in.enable = in.accFinish = dut.finish & (1u << i);
                in.token = direct ? out.osValid : token;
                token = out.token;
                row.clock(in);
            }
            tick();
            for (unsigned i = 0; i < rows.size(); ++i) {
                unsigned prev = (before >> (2*i)) & 3;
                unsigned next = (dut.states >> (2*i)) & 3;
                check(next == unsigned(rows[i].state), "row next state mismatch");
                if (prev == 0 && next == 2) {
                    check(done & (1u << i), "missing row completion");
                    entered |= 1u << i;
                }
                if (prev == 0 && next == 1)
                    waited |= 1u << i;
                if (prev == 2 && next == 0)
                    finished |= 1u << i;
            }
        }
        check(finished == 255 && dut.states == 0, "incomplete stream");
        check(direct ? (entered == 255 && !waited) : (!entered && waited == 255),
              "row coverage");
        std::cout << (direct ? "DIRECT token" : "CHAIN token") << " lag=" << lag
                  << " row0..7 02 mask=" << entered << " wait mask=" << waited
                  << " MATCH\n";
    }
};
} // namespace

int main()
try
{
    Bench bench;
    bench.checkStable();
    bench.checkInjected();
    for (int lag : {2, 13, 21})
        bench.checkRows(false, lag);
    bench.checkRows(true, 0);
    return 0;
}
catch (const std::exception &err)
{
    std::cerr << err.what() << '\n';
    return 1;
}
