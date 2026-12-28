// Replay real CPU CSR and SRAM inputs. No RTL signal is used to drive gem5.
#include "brs/sau/timing_sau.hh"

#include <iostream>
#include <string>

using namespace gem5::brs;

int main()
{
    TimingSau sau;
    sau.enableExperimentalModes(false);
    sau.reset();
    unsigned edge = 0, target;
    SauRequest req{};
    SauMemoryResponse response{};
    std::string hex;
    while (std::cin >> target >> req.csrWrite >> req.csrRead >> req.csrAddr >>
           req.writeData >> response.valid >> hex) {
        if (target <= edge || hex.size() > 64)
            return 2;
        hex.insert(0, 64 - hex.size(), '0');
        for (unsigned i = 0; i < 32; ++i)
            response.readData[i] = std::stoul(hex.substr(62 - 2*i, 2), nullptr, 16);
        while (edge < target) {
            ++edge;
            const auto mem = sau.evaluateMemory();
            const auto &sched = sau.schedulerState();
            std::cout << edge << ' ' << mem.crossbarStart << ' ' << mem.crossbarDone
                      << ' ' << unsigned(sched.cur_state)
                      << ' ' << unsigned(sched.cur_ins_state)
                      << ' ' << unsigned(sau.registerAddrState().state)
                      << ' ' << unsigned(sau.memAddrState().state)
                      << ' ' << unsigned(sau.registerFileInState().state)
                      << ' ' << unsigned(sau.feeder_model.current_state.output_state)
                      << ' ' << unsigned(sau.unload_addr.registerAddrState().state)
                      << ' ' << unsigned(sau.sa_feeder_model.update_state)
                      << ' ' << sau.rf_out_model.unloadActive();
            for (const auto &row : sau.sa_feeder_model.engine.rows)
                std::cout << ' ' << unsigned(row.state);
            std::cout << '\n';
            if (edge == target)
                sau.clockTick(req, response);
            else
                sau.clockTick({}, {});
        }
    }
    return std::cin.eof() ? 0 : 2;
}
