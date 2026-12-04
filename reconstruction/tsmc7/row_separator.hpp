#pragma once
#include "islands.hpp"
#include <numeric>
#include <climits>
#include <optional>

namespace stdgen::n7 {
// Removing the supply vertices and one shared signal can break a transistor
// graph into independent rows. Evaluate the physical lower bound for each
// separator; every original finger, including rail-only devices, is assigned.
inline std::optional<std::array<Cell,2>> separated_pair(const Cell& cell) {
    const int n=static_cast<int>(cell.devices.size());
    auto signal=[](const std::string& s){return s!="VSS" && s!="VDD";};
    std::map<std::string,std::vector<int>> uses;
    std::vector<bool> active(n);
    for (int i=0;i<n;++i) {
        const auto& d=cell.devices[i];
        for (auto s:{&d.source,&d.drain,&d.gate}) if (signal(*s)) {
            uses[*s].push_back(i);
            active[i]=true;
        }
    }
    std::optional<std::array<Cell,2>> best;
    std::pair<int,int> score{INT_MAX,INT_MAX};
    for (const auto& [cut,contacts]:uses) {
        if (contacts.size()<2) continue;
        std::vector<int> group(n);
        std::iota(group.begin(),group.end(),0);
        auto leader=[&](int i) {
            while (i!=group[i]) {group[i]=group[group[i]];i=group[i];}
            return i;
        };
        for (const auto& [net,ids]:uses) if (net!=cut) {
            for (int i:ids) group[leader(i)]=leader(ids.front());
        }
        std::map<int,std::vector<int>> parts;
        for (int i=0;i<n;++i) if (active[i]) parts[leader(i)].push_back(i);
        if (parts.size()!=2) continue;
        std::array<std::vector<int>,2> ids{parts.begin()->second,parts.rbegin()->second};
        for (int i=0;i<n;++i) if (!active[i]) {
            int dest=ids[0].size()<=ids[1].size() ? 0 : 1;
            ids[dest].push_back(i);
        }
        std::array<Cell,2> rows;
        bool supported=true;
        for (int r:{0,1}) {
            std::sort(ids[r].begin(),ids[r].end());
            std::set<std::string> present;
            int pmos=0;
            for (int i:ids[r]) {
                const auto& d=cell.devices[i];
                rows[r].devices.push_back(d);
                pmos+=d.pmos;
                present.insert({d.gate,d.source,d.drain});
            }
            if (2*pmos!=int(ids[r].size()) || !present.count(cut)) supported=false;
            for (const auto& pin:cell.pins)
                if (signal(pin) && pin!=cut && present.count(pin)) rows[r].pins.push_back(pin);
            rows[r].pins.push_back(cut);
            rows[r].name=cell.name;
        }
        if (!supported) continue;
        int a=diffusion_lower_bound(rows[0]),b=diffusion_lower_bound(rows[1]);
        auto cost=std::make_pair(std::max(a,b),std::abs(a-b));
        if (cost<score) {score=cost;best=std::move(rows);}
    }
    return best;
}
}
