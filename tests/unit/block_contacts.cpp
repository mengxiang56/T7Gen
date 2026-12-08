#include "tech/tsmc7/block_contacts.hpp"
#include <iostream>
#include <stdexcept>

int main() {
    using namespace stdgen::n7;
    auto deadline=std::chrono::steady_clock::now()+std::chrono::minutes(1);
    std::vector<DiffusionGroup> groups;
    for (int band:{0,1}) for (int i:{0,1,2}) {
        int col=24+2*i;
        groups.push_back({i==1 ? "net07" : (band ? "net06" : "net04"),
                          {{col,band ? 8 : 2},{col,band ? 6 : 4}}});
    }
    // Reconstruct the two diffusion chains and pass them through the same
    // terminal-group builder used by route_whole. All three nets have
    // multiple physical groups even without a signal port declaration.
    stdgen::Config cfg{};
    cfg.rows=2;
    cfg.nppn=1;
    cfg.technology="tsmc7-h240-p57-svt";
    stdgen::Cell cell{"projection",{},{}};
    stdgen::Placement block{{},{},30};
    for (bool upper:{false,true}) {
        std::string rail=upper ? "VDD" : "VSS",side=upper ? "net06" : "net04";
        std::string chain[]={rail,side,"net07",side,rail};
        for (int i=0;i<4;++i) {
            stdgen::Fet fet{(upper ? "P" : "N")+std::to_string(i),chain[i],
                           i==1 || i==2 ? "C" : "B",chain[i+1],rail,upper,2};
            cell.devices.push_back(fet);
            (upper ? block.p : block.n).push_back({fet,22+2*i,false});
        }
    }
    auto extracted=block_diffusions(cell,block,cfg);
    if (extracted.size()!=6 || block_contacts_feasible(extracted,deadline))
        throw std::logic_error("measured device chains escaped block filtering");
    unsigned legal=0;
    for (int bitmap=0;bitmap<64;++bitmap) {
        auto fixed=groups;
        for (size_t i=0;i<fixed.size();++i)
            fixed[i].sites={groups[i].sites[(bitmap>>i)&1]};
        legal+=block_contacts_feasible(fixed,deadline);
    }
    if (legal || block_contacts_feasible(groups,deadline)) throw std::logic_error("missed dead MD/CM0 window");
    // Keep all six independent terminals, moving the right column by one CPP.
    for (auto& group:groups) for (auto& site:group.sites) if (site.first==28) site.first+=2;
    if (!block_contacts_feasible(groups,deadline)) throw std::logic_error("rejected legal MD/CM0 window");
    std::cout<<"measured six groups: 0/64, widened diffusion pattern feasible\n";
}
