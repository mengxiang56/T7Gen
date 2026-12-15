#include "placement/area_seeds.hpp"
#include "placement/placement_internal.hpp"
#include "tech/tsmc7/islands.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <numeric>
#include <tuple>

namespace stdgen::placement {
std::vector<std::vector<int>> diffusion_assignments(const Cell& cell,const DeviceGroups& groups,
                                                     const PlacementFeedback& budget) {
    constexpr size_t max_components=11,keep=8;
    auto stopped=[&] {
        return Config::Clock::now()>=budget.deadline || (budget.cancelled && budget.cancelled());
    };
    if (groups.size()<2 || stopped()) return {};
    // Local packing may split a large diffusion component into multiple
    // blocks. Reassemble it for seeding, never splitting a library block.
    std::vector<int> owner(groups.size());
    std::iota(owner.begin(),owner.end(),0);
    std::map<std::string,size_t> seen;
    for (size_t i=0;i<groups.size();++i) for (auto id:groups[i]) {
        const auto& f=cell.devices.at(id);
        for (auto* net:{&f.drain,&f.source}) if (!is_supply(*net)) {
            const int same=owner[seen.emplace(*net,i).first->second];
            const int old=owner[i];
            if (old!=same) std::replace(owner.begin(),owner.end(),old,same);
        }
    }
    std::map<int,int> remap;
    for (auto& id:owner) id=remap.emplace(id,int(remap.size())).first->second;
    if (remap.size()<2 || remap.size()>max_components) return {};
    // Fix the final component to row zero to eliminate row-exchange
    // symmetry. Preserve the diffusion bound as a soft cost only: SA
    // remains free to migrate blocks and change both rows' bounds.
    using Rank=std::tuple<int,int,int,unsigned>;
    std::map<Rank,std::vector<int>> ranked;
    for (unsigned mask=1;mask<(1u<<(remap.size()-1));++mask) {
        if (stopped()) return {};
        std::array<Cell,2> rows;
        std::map<std::string,int> nets;
        std::vector<int> assignment;
        for (size_t i=0;i<groups.size();++i) {
            const int r=(mask>>owner[i])&1;
            assignment.push_back(r);
            for (auto id:groups[i]) {
                const auto& f=cell.devices[id];
                rows[r].devices.push_back(f);
                for (auto* net:{&f.drain,&f.source,&f.gate}) if (!is_supply(*net)) nets[*net]|=1<<r;
            }
        }
        const int a=n7::diffusion_lower_bound(rows[0])/n7::pitch;
        const int b=n7::diffusion_lower_bound(rows[1])/n7::pitch;
        const int crossing=std::count_if(nets.begin(),nets.end(),[](const auto& net){return net.second==3;});
        ranked.emplace(Rank{std::max(a,b)+crossing,std::max(a,b),std::abs(a-b),mask},std::move(assignment));
        if (ranked.size()>keep) ranked.erase(std::prev(ranked.end()));
    }
    std::vector<std::vector<int>> out;
    for (auto& entry:ranked) out.push_back(std::move(entry.second));
    return out;
}
}
