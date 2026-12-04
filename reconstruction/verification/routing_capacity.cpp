// More nets cross the central cut than the single-row routing graph can carry.
// Exercise GA selection/mutation/convergence and the partial-result API directly.
#include "../core.hpp"

#include <cstdlib>
#include <iostream>
#include <stdexcept>

int main() {
    using namespace stdgen;
    Config cfg{};
    cfg.rows = 1;
    cfg.cpp = 54;
    cfg.nppn = 1;
    constexpr int half = 4;
    Placement placement{{}, {}, 4*half};
    Cell cell{"CROSS", {"VDD","VSS"}, {}};
    for (bool pmos : {false,true}) {
        std::string rail = pmos ? "VDD" : "VSS";
        std::string prefix = pmos ? "P" : "N";
        auto diffusion = [&](int site) {
            if (site == half) return rail;
            return prefix + std::to_string(site < half ? site : site - half - 1);
        };
        for (int i = 0; i < 2*half; ++i) {
            Fet f{prefix+std::to_string(i), diffusion(i), "G"+std::to_string(i%half),
                  diffusion(i+1), rail, pmos, 2};
            cell.devices.push_back(f);
            (pmos ? placement.p : placement.n).push_back({f,2*i,false,0});
        }
    }
    ::setenv("STDGEN_SEED", "3", 1);
    const auto results = route(cell, placement, cfg);
    int routed = 0;
    for (const auto& net : results) {
        if (net.connected) {
            if (net.edges.empty()) throw std::runtime_error("missing connected path");
            ++routed;
        }
    }
    std::cout << "Connected " << routed << " of " << results.size() << " nets\n";
    return results.size() == 12 && routed > 0 && routed < 12 ? 0 : 1;
}
