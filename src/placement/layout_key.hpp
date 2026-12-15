#pragma once
#include "tech/tsmc7/grid.hpp"
#include "tech/tsmc7/local_interconnect.hpp"
#include <map>
#include <string_view>
#include <tuple>

namespace stdgen::placement {
struct SignalCounts { int signals,crossings; };
// Count inter-row signals once per net, including when multiple
// fingers span more than two rows. Supply rails do not need handoff.
inline SignalCounts signal_counts(const Placement& p) {
    std::map<std::string_view,int> first;
    int count=0;
    for (auto band:{&p.n,&p.p}) for (const auto& d:*band)
        for (auto net:{&d.fet.drain,&d.fet.gate,&d.fet.source}) {
            if (n7::rail(*net)) continue;
            auto& row=first.emplace(*net,d.row).first->second;
            if (row>=0 && row!=d.row) {++count;row=-1;}
        }
    return {int(first.size()),count};
}

// Geometry is independent of input enumeration and parallel finger names.
// Resist merging a reflected site unless the actual S/D nets are identical.
using DeviceSites=std::vector<std::tuple<int,int,bool,std::string,std::string,std::string>>;
using LayoutKey=std::tuple<int,bool,DeviceSites>;
inline LayoutKey layout_key(const Placement& p) {
    DeviceSites sites;
    sites.reserve(p.n.size()+p.p.size());
    for (auto* band:{&p.n,&p.p}) for (const auto& d:*band) {
        const auto& f=d.fet;
        sites.emplace_back(d.row,d.x,f.pmos,d.flipped ? f.source:f.drain,
                           f.gate,d.flipped ? f.drain:f.source);
    }
    std::sort(sites.begin(),sites.end());
    return {p.width,p.extra_routing_site,std::move(sites)};
}

// Compare only candidates which already passed physical acceptance.
// Use drawn metal spans as a tie-break, not as an extracted RC estimate.
struct RoutedCost {
    long long row_cpp=0,metal_span=0;
    size_t vias=0;
    bool operator<(const RoutedCost& b) const {
        return std::tie(row_cpp,metal_span,vias)<std::tie(b.row_cpp,b.metal_span,b.vias);
    }
};
}
