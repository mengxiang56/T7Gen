#pragma once
#include "tech/tsmc7/cuts.hpp"
#include "tech/tsmc7/pin_access.hpp"

namespace stdgen::n7 {
// Place an alternative M2 pin on a free M1 column of the same connected M0 segment.
inline std::vector<H240PinLanding> pin_landings(const Placement& p,const std::vector<NetRoute>& routes) {
    const int w=width(p);
    TopMetal m2(routes,w,p.metal_style==H240MetalStyle::TrackAligned);
    if (m2.bars.size()!=1) return {};
    auto bar=m2.bars.front();
    if (p.narrow_m2_tracks) {
        int track=*m2.tracks.begin();
        bar.cy=y(track)+40;
        bar.mask=(track/2)%2 ? 255 : 256;
    }
    std::vector<const NetRoute*> owners;
    std::set<int> occupied;
    for (const auto& net:routes) {
        owners.push_back(&net);
        for (const auto& [a,b]:net.edges) for (const auto& pt:{a,b})
            if (pt.z==3) occupied.insert(pt.col);
    }
    const auto cuts=plan_cuts(owners,w);
    if (cuts.violations) return {};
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
        // Locate the actual interval between cuts containing an M0 point of
        // this net. A track may carry several disconnected nets.
        std::map<std::pair<int,int>,int> sites;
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
                if (px-156<0 || px+156>w) continue;
                sites.emplace(std::make_pair(col,t),pt.col);
            }
        }
        for (auto [site,anchor]:sites) for (int cy:{120,200,280,360}) {
            auto [col,t]=site;
            // On the H240 grid a pair of 40 nm, opposite-mask bars needs
            // at least 35 nm of side spacing when they overlap in X.
            if (m2_track_mask(cy)==bar.mask || std::abs(bar.cy-cy)<150) continue;
            // Prefer the side reached by this M0 track. Avoid crossing the
            // cell with a new M1 wire just to reach the opposite rail.
            if ((y(t)<height/2)!=(cy<height/2)) continue;
            H240PinLanding landing{net.name,col,t,cy,m2_track_mask(cy),anchor};
            if (!native_cuts(owners,w,nullptr,&landing).violations) options.push_back(landing);
        }
    }
    return options;
}
}
