#pragma once
#include "cuts.hpp"
#include "pin_access.hpp"

namespace stdgen::n7 {
// A pin near a mirror boundary can force two independent escape wires to
// terminate nose-to-nose. Use an unused M1 column on the same connected M0
// segment for an alternative M2 pin. Coordinates are in half nanometres.
inline std::vector<H240PinLanding> pin_landings(const Placement& p,const std::vector<NetRoute>& routes) {
    const int w=width(p);
    TopMetal m2(routes,p.metal_style==H240MetalStyle::TrackAligned ? w : 0);
    if (m2.bars.size()!=1) return {};
    const auto& bar=m2.bars.front();
    std::vector<const NetRoute*> owners;
    std::set<int> occupied;
    for (const auto& net:routes) {
        owners.push_back(&net);
        for (const auto& [a,b]:net.edges) for (const auto& pt:{a,b})
            if (pt.z==3) occupied.insert(pt.col);
    }
    const auto cuts=plan_cuts(owners,w,p.flexible_contacts);
    std::map<int,std::vector<int>> boundaries;
    for (auto cut:cuts.cuts) boundaries[cut.track].push_back(cut.center);
    for (int t:{2,4,6,8}) {
        auto& stops=boundaries[t];
        stops.push_back(0);stops.push_back(w);
        std::sort(stops.begin(),stops.end());
    }
    std::vector<H240PinLanding> options;
    for (const auto& net:routes) {
        if (net.pin.z!=3) continue;
        const int pin_x=x(net.pin.col),edge=std::min(pin_x,w-pin_x);
        if (edge>m2_tip_inset) continue;
        // Locate the actual interval between cuts containing an M0 point of
        // this net. A track may carry several disconnected nets.
        std::set<std::pair<int,int>> sites;
        for (const auto& [a,b]:net.edges) for (const auto& pt:{a,b}) {
            if (pt.z!=1) continue;
            int t=pt.y/18;
            const auto& stops=boundaries.at(t);
            auto end=std::upper_bound(stops.begin(),stops.end(),x(pt.col));
            int lo=*std::prev(end),hi=*end;
            for (int col=0;col<=last_column(p);col+=2) {
                int px=x(col);
                // The new 20 nm VIA0 must clear a 24 nm M0 cut by 9 nm.
                if (occupied.count(col) || px-lo<62 || hi-px<62) continue;
                if (std::min(px,w-px)<=edge || px-156<m2_tip_inset || w-px-156<m2_tip_inset) continue;
                sites.emplace(col,t);
            }
        }
        for (auto [col,t]:sites) for (int cy:{120,200,280,360}) {
            // On the H240 grid a pair of 40 nm, opposite-mask bars needs
            // at least 35 nm of side spacing when they overlap in X.
            if (m2_track_mask(cy)==bar.mask || std::abs(bar.cy-cy)<150) continue;
            // Prefer the side reached by this M0 track. Avoid crossing the
            // cell with a new M1 wire just to reach the opposite rail.
            if ((y(t)<height/2)!=(cy<height/2)) continue;
            options.push_back({net.name,col,t,cy,m2_track_mask(cy)});
        }
    }
    return options;
}
}
