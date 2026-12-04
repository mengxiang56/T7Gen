#pragma once
#include "grid.hpp"
#include <algorithm>
#include <cstdlib>
#include <map>
#include <iterator>
#include <stdexcept>
#include <utility>
#include <vector>

namespace stdgen::n7 {
// The M0 grating becomes a set of wires only after cutting it between owners.
// Use the same cut plan to rank router candidates and to stream their polygons.
struct Cut { int track, center; };
struct CutPlan {
    std::vector<Cut> cuts;
    int violations = 0;
    int via_shift(int column,int track) const {
        int offset=0;
        for (auto cut:cuts) if (cut.track==track) {
            int gap=x(column)-cut.center;
            if (std::abs(gap)==pitch/2) offset+=(gap>0 ? 5 : -5);
        }
        return offset;
    }
};

inline CutPlan plan_cuts(const std::vector<const NetRoute*>& routes, int width,bool stagger=false) {
    struct Landing { const NetRoute* owner; bool via; };
    std::map<int,std::map<int,Landing>> tracks;
    for (auto route : routes) {
        for (const auto& [a,b] : route->edges) {
            for (const auto& pt : {a,b}) {
                if (pt.z!=1 && pt.z!=2) continue;
                auto& landing=tracks[pt.y/18][pt.col];
                if (landing.owner && landing.owner!=route)
                    throw std::runtime_error("H240 M0 route overlap");
                landing.owner=route;
                landing.via |= pt.z==2;
            }
        }
    }
    CutPlan plan;
    for (auto route:routes) {
        std::map<int,int> gates;
        for (const auto& point:route->terminals) if (point.col%2)
            if (++gates[point.col]==2) ++plan.violations;
    }
    const int contact_violations=plan.violations;
    std::vector<std::vector<int>> legal_centers;
    for (const auto& [track,owners] : tracks) {
        auto prev=owners.begin();
        for (auto it=std::next(prev);it!=owners.end();++it) {
            if (prev->second.owner!=it->second.owner) {
                const int left=x(prev->first),right=x(it->first);
                const int middle=(left+right)/2;
                // 24 nm cut width, 84 nm space to the other cut, and 9 nm
                // edge-to-edge clearance to a 20 nm VIA0. Units here are 0.5 nm.
                int best=middle,score=100;
                std::vector<int> legal;
                for (int center=left+pitch/2;center<right;center+=pitch/2) {
                    int bad=(center<216 || width-center<216)
                        + (prev->second.via && center-left+(stagger ? 5 : 0)<62)
                        + (it->second.via && right-center+(stagger ? 5 : 0)<62);
                    if (stagger && !bad) legal.push_back(center);
                    for (auto cut:plan.cuts)
                        if (m0_mask(cut.track)==m0_mask(track) && std::abs(cut.center-center)<216
                            && !(stagger && cut.center==center && cut.track!=track))
                            ++bad;
                    if (std::make_pair(bad,std::abs(center-middle)) <
                        std::make_pair(score,std::abs(best-middle))) {
                        score=bad;
                        best=center;
                    }
                }
                if (stagger) {
                    std::stable_sort(legal.begin(),legal.end(),[&](int a,int b){
                        return std::abs(a-middle)<std::abs(b-middle);
                    });
                    legal_centers.push_back(std::move(legal));
                }
                plan.violations+=score;
                plan.cuts.push_back({track,best});
            }
            prev=it;
        }
    }
    if (stagger && plan.violations>contact_violations && std::none_of(legal_centers.begin(),legal_centers.end(),
                                                    [](const auto& v){return v.empty();})) {
        // Reconsider earlier cuts when a later cut of the same mask cannot fit.
        // Two aligned cuts on alternating tracks stream as one continuous cut.
        std::vector<size_t> order(plan.cuts.size());
        for (size_t i=0;i<order.size();++i) order[i]=i;
        std::stable_sort(order.begin(),order.end(),[&](size_t a,size_t b){
            return legal_centers[a].size()<legal_centers[b].size();
        });
        auto trial=plan.cuts;
        // Bound the cut search for an individual GA chromosome. A failed search
        // retains the original cut plan and its nonzero conflict score.
        unsigned examined=0;
        constexpr unsigned limit=16384;
        auto assign=[&](auto&& self,size_t idx)->bool {
            if (idx==order.size()) return true;
            auto i=order[idx];
            for (int center:legal_centers[i]) {
                if (examined>=limit) return false;
                ++examined;
                bool fits=true;
                for (size_t j=0;j<idx && fits;++j) {
                    auto other=trial[order[j]];
                    if (m0_mask(other.track)==m0_mask(trial[i].track))
                        fits=std::abs(other.center-center)>=216 || (other.center==center && other.track!=trial[i].track);
                }
                if (fits) {
                    trial[i].center=center;
                    if (self(self,idx+1)) return true;
                }
            }
            return false;
        };
        if (assign(assign,0)) {plan.cuts=std::move(trial);plan.violations=contact_violations;}
    }
    return plan;
}
}
