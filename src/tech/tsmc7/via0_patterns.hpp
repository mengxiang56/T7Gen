#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>
#include <cstdlib>
#include <utility>

namespace stdgen::n7 {
// Half-nanometre coordinates of 20 nm square holes. A domain is an
// interval containing the remaining center positions on one M1 stripe.
inline constexpr std::array<int,3> via0_shifts{0,-5,5};
struct Via0Interval {int left,right,y;};

inline bool t0_separator(int dx,int dy) {
    // V0_T0S1 and V0_T0S2, for SVIA0 only.
    return (std::min(dx,dy)<100 && std::max(dx,dy)<178) ||
           (std::min(dx,dy)>=100 && dx<174 && dy<174 && dx*dx+dy*dy<174*174);
}

// An isolated reduced W5 on three adjacent 57 nm stripes. The outer
// stripes have one spoke each; the middle stripe has both rim tips and
// the hub. All eight native track arrangements and all 3^5 offsets
// were checked against RET TP. A partially fixed interval must contain
// only the supported offset domain.
inline bool native_t0_wheel(const std::vector<int>& component,const std::vector<Via0Interval>& vias) {
    if (component.size()!=5) return false;
    std::array<std::pair<int,int>,5> sites;
    for (int k=0;k<5;++k) {
        const auto& via=vias[component[k]];
        const int axis=((via.left+via.right+57)/114)*57;
        auto legal=[axis](int x){return x==axis || std::abs(x-axis)==5;};
        if (!legal(via.left) || !legal(via.right)) return false;
        sites[k]={axis,via.y};
    }
    std::sort(sites.begin(),sites.end());
    const int axis=sites[2].first, bottom=sites[1].second;
    auto inner=[bottom](int y){return y-bottom==80 || y-bottom==160;};
    return sites[0].first==axis-114 && sites[4].first==axis+114 &&
           sites[1].first==axis && sites[3].first==axis &&
           sites[3].second-bottom==240 && inner(sites[2].second) &&
           inner(sites[0].second) && inner(sites[4].second);
}

// A link made at the widest possible separation exists at every remaining
// offset. Peeling the resulting graph is safe during search as well as on
// printed rectangles. Permit the calibrated native odd wheel. Other surviving
// cores are excluded conservatively. Native 37 nm stripes cannot
// realize the 60 nm CCP continuous-via exemption.
inline std::vector<int> via0_pattern_conflict(const std::vector<Via0Interval>& vias) {
    if (vias.size()<4) return {};
    using Graph=std::vector<std::vector<int>>;
    std::array<Graph,4> graphs;
    for (auto& graph:graphs) graph.resize(vias.size());
    for (int i=0;i<int(vias.size());++i) for (int j=0;j<i;++j) {
        auto a=vias[i],b=vias[j];
        int dx=std::max(a.right-b.left,b.right-a.left)-40;
        int dy=std::abs(a.y-b.y)-40;
        bool horizontal=dy<0 && dx<74;
        bool vertical=dx<0 && dy<82;
        const bool links[]={horizontal || (vertical && dy<74),vertical,horizontal,t0_separator(dx,dy)};
        for (int g=0;g<4;++g) if (links[g]) {
            graphs[g][i].push_back(j);
            graphs[g][j].push_back(i);
        }
    }
    // CELL.VIA0.R.22, CELL.VIA0.R.26, H240.VIA0.R.32.
    constexpr int limits[]={4,9,3};
    for (int g=0;g<3;++g) {
        std::vector<bool> seen(vias.size());
        for (int i=0;i<int(vias.size());++i) if (!seen[i] && !graphs[g][i].empty()) {
            std::vector<int> component{i};
            seen[i]=true;
            for (size_t k=0;k<component.size();++k)
                for (int j:graphs[g][component[k]]) if (!seen[j]) {
                    seen[j]=true;component.push_back(j);
                }
            if (int(component.size())>limits[g]) return component;
        }
    }
    const auto& edges=graphs.back();
    std::vector<int> degree,peel,core;
    for (int i=0;i<int(vias.size());++i) {
        degree.push_back(int(edges[i].size()));
        if (degree[i]<3) peel.push_back(i);
    }
    for (size_t k=0;k<peel.size();++k)
        for (int j:edges[peel[k]]) if (--degree[j]==2) peel.push_back(j);
    std::vector<int> conflict;
    for (int i=0;i<int(vias.size());++i) if (degree[i]>=3) {
        core={i};
        degree[i]=0;
        for (size_t k=0;k<core.size();++k) for (int j:edges[core[k]]) if (degree[j]>=3) {
            degree[j]=0;
            core.push_back(j);
        }
        if (!native_t0_wheel(core,vias)) conflict.insert(conflict.end(),core.begin(),core.end());
    }
    // Keep operand order stable for router repair and cut-domain branching.
    std::sort(conflict.begin(),conflict.end());
    return conflict;
}
}
