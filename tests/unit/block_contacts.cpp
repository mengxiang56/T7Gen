#include "tech/tsmc7/block_contacts.hpp"
#include <iostream>
#include <stdexcept>

namespace {
using namespace stdgen::n7;
using Deadline=std::chrono::steady_clock::time_point;

void gate_choices(Deadline end) {
    for (int track:{4,6}) for (int adjacent:{0,2}) {
        // Use the same owner so only MD-to-MP clearance can reject this pair.
        std::vector<DiffusionGroup> groups{{"N",{{1,track}}},{"N",{{adjacent,track}}}};
        if (block_contacts_feasible(groups,end))
            throw std::logic_error("MP overlaps adjacent extended MD");
        groups.front().sites.emplace_back(1,10-track);
        if (!block_contacts_feasible(groups,end))
            throw std::logic_error("opposite inner track should clear the MD");
    }
    std::vector<DiffusionGroup> split{{"A",{{3,4}}},{"B",{{3,6}}}};
    if (block_contacts_feasible(split,end)) throw std::logic_error("two MPs on one gate column");
    split.back().sites.emplace_back(5,6);
    if (!block_contacts_feasible(split,end)) throw std::logic_error("unused MP consumed its gate column");

    // Three owners on track 4 would force CM0 at columns 2 and 4.
    std::vector<DiffusionGroup> pitch{{"A",{{1,4}}},{"B",{{3,4}}},{"C",{{5,4}}}};
    if (block_contacts_feasible(pitch,end)) throw std::logic_error("gate contacts bypassed CM0 pitch");
    pitch.back().sites={{7,4}};
    if (!block_contacts_feasible(pitch,end)) throw std::logic_error("rejected cuts at two CPP pitch");
}

void dense_contacts(Deadline end) {
    std::vector<DiffusionGroup> groups;
    for (int col:{2,4,6}) groups.push_back({"N"+std::to_string(col),{{col,2},{col,4}}});
    for (int col:{4,6}) groups.push_back({"P"+std::to_string(col),{{col,8},{col,6}}});
    if (!block_contacts_feasible(groups,end)) throw std::logic_error("5-CPP MD-only control");
    for (int col:{1,3,5,7,9}) groups.push_back({"G"+std::to_string(col),{{col,4},{col,6}}});
    if (block_contacts_feasible(groups,end)) throw std::logic_error("accepted dense 5-CPP gate/MD pattern");
    for (auto& g:groups) for (auto& site:g.sites) if (site.first>4) site.first+=2;
    if (!block_contacts_feasible(groups,end)) throw std::logic_error("rejected widened 6-CPP gate/MD pattern");
}

void gate_escape(Deadline end) {
    for (int t:{4,6}) {
        // The fixed odd sites at 1 and 5 require a cut at 2 and 4,
        // respectively, isolating the gate at 3 from every VIA0.
        std::vector<DiffusionGroup> trapped{{"L",{{1,t}}},{"G",{{3,t}}},{"R",{{5,t}}}};
        if (block_contacts_feasible(trapped,end)) throw std::logic_error("accepted isolated odd gate");
        for (int neighbor:{0,2}) {
            auto open=trapped;
            open[neighbor].net="G";
            if (!block_contacts_feasible(open,end)) throw std::logic_error("rejected one-sided gate escape");
        }
        trapped[1].sites.emplace_back(3,10-t);
        if (!block_contacts_feasible(trapped,end)) throw std::logic_error("unused trapped gate choice constrained M0");
    }
}
}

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
    auto extracted=block_diffusions(cell,block);
    if (extracted.size()!=6 || block_contacts_feasible(extracted,deadline))
        throw std::logic_error("measured device chains escaped block filtering");
    // B and net04 recur as gates outside the block. C only recurs as a
    // diffusion, so its own MPs are mandatory. All six MD groups remain.
    cell.devices.push_back({"other1","C","B","VSS","VBB",false,2});
    cell.devices.push_back({"other2","Z","net04","VSS","VBB",false,2});
    for (bool full:{false,true}) {
        auto contacts=block_contacts(cell,block,full);
        std::map<std::string,int> gates;
        size_t md=0;
        for (const auto& g:contacts) {
            if (std::any_of(g.sites.begin(),g.sites.end(),[](auto s){return s.first%2;})) {
                ++gates[g.net];
            } else {
                if (md>=extracted.size() || g.net!=extracted[md].net || g.sites!=extracted[md].sites)
                    throw std::logic_error("changed local diffusion projection");
                ++md;
            }
        }
        std::map<std::string,int> expected{{"C",2}};
        if (full) expected.emplace("B",2);
        if (md!=extracted.size() || gates!=expected) throw std::logic_error("incorrect cross-block gate projection");
    }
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
    gate_choices(deadline);
    dense_contacts(deadline);
    gate_escape(deadline);
    std::cout<<"PASS six MD groups 0/64, gate clearance and column capacity, one-sided gate escape, cross-block projection, widened gate/MD pattern\n";
}
