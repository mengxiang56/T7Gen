#pragma once
#include "physical_tracks.hpp"
#include "row_rules.hpp"
#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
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
    std::map<std::pair<int,int>,int> via_offsets{};
    int via_shift(int column,int track) const {
        if (!via_offsets.empty()) return via_offsets.at({column,track});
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
// Half-nm units. On each face select centres of the 24 x 160 nm B cuts
// whose short ends enter CCP_9. Two 61.5 nm spaces grown by 24 nm on
// each side form the minimum 195 nm P855 group (three centres).
inline std::set<int> checked_cm0b(const std::set<int>& centers) {
    std::set<int> checked;
    for (int c:centers)
        if (centers.count(c+171) && centers.count(c+342))
            checked.insert({c,c+171,c+342});
    return checked;
}

inline bool cm0b_seam_ok(const std::set<int>& lower,const std::set<int>& upper) {
    auto checked=checked_cm0b(lower);
    auto other=checked_cm0b(upper);
    checked.insert(other.begin(),other.end());
    int first=0,last=0;
    bool started=false;
    for (int c:checked) {
        // Each interval is 48 units wide. Horizontal close by 34 units
        // per side joins gaps up to 68 units inside the common CCP_9 band.
        if (!started || c-last>48+68) first=c;
        started=true;
        if (c-first+48>390) return false;
        last=c;
    }
    return true;
}

// Evaluate a library-independent envelope of legal site translations. Fixed
// lateral cuts at 0 and w are shared with the next leaf; its first long cut
// may complete a boundary pair. A mirror reverses the same 171-unit pitch.
inline bool cm0b_boundary_ok(std::set<int> centers,int w) {
    centers.insert({-171,0,w,w+171});
    for (int c:checked_cm0b(centers)) {
        for (int shift:{-pitch,pitch}) {
            int start=c+shift;
            if (!cm0b_seam_ok(centers,{start,start+171,start+342})) return false;
        }
    }
    return true;
}

inline bool cm0b_plan_ok(const CutPlan& plan,int w) {
    std::map<int,int> tracks;
    for (auto cut:plan.cuts) {
        if (cut.track==2) tracks[cut.center]|=1;
        if (cut.track==6) tracks[cut.center]|=2;
    }
    std::set<int> centers;
    for (auto [center,mask]:tracks) if (mask==3) centers.insert(center);
    return cm0b_boundary_ok(centers,w);
}

inline bool exposed_b_edge(int row,int rows) {
    return row==0 || (row==rows-1 && row%2==1);
}

// Resolve the cut and VIA0 coordinates together on one native device row.
// The two like-coloured signal tracks are 80 nm apart; aligned 80 nm cuts
// form a single 160 nm rectangle (including its BCM companion in draw()).
inline CutPlan native_cuts(const std::vector<const NetRoute*>& routes,int width,bool exposed=false) {
    using Site=std::pair<int,int>; // column, local track
    std::map<int,std::map<int,std::string>> owners;
    std::map<Site,std::string> vias;
    CutPlan plan;
    for (const auto* net:routes) for (auto [a,b]:net->edges) for (auto p:{a,b}) {
        if (p.z!=1 && p.z!=2) continue;
        int t=p.y/18;
        auto& owner=owners[t][p.col];
        if (!owner.empty() && owner!=net->name) {plan.violations=1;return plan;}
        owner=net->name;
        if (p.z==2) vias[{p.col,t}]=owner;
    }
    struct Gap {int t;std::vector<int> choices;};
    std::vector<Gap> gaps;
    for (auto& [t,axis]:owners) for (auto it=std::next(axis.begin());it!=axis.end();++it) {
        auto prev=std::prev(it);
        if (prev->second==it->second) continue;
        int a=x(prev->first),b=x(it->first);
        Gap gap{t,{}};
        for (int c=a+57;c<b;c+=57)
            if (std::min(c,width-c)>=228 || (m0_mask(t)==256 && std::min(c,width-c)==171))
                gap.choices.push_back(c);
        std::stable_sort(gap.choices.begin(),gap.choices.end(),[&](int l,int r){return std::abs(2*l-a-b)<std::abs(2*r-a-b);});
        gaps.push_back(std::move(gap));
    }
    std::stable_sort(gaps.begin(),gaps.end(),[](const Gap& a,const Gap& b){return a.choices.size()<b.choices.size();});
    unsigned attempts=0;
    auto offsets=[&](auto&& self,auto it)->bool {
        if (++attempts>16384) return false;
        if (it==vias.end()) return true;
        auto [col,t]=it->first;
        for (int shift:{0,-5,5}) {
            int cx=x(col)+shift;
            if (std::any_of(plan.cuts.begin(),plan.cuts.end(),[&](Cut cut){return cut.track==t && std::abs(cx-cut.center)<62;})) continue;
            bool clear=true;
            for (auto [site,delta]:plan.via_offsets) {
                auto square=[](int x,int t){return Rectangle{159,250,x-20,y(t)-20,x+20,y(t)+20};};
                auto pad=[](int col,int t){return Rectangle{31,m1_mask(col),x(col)-37,y(t)-140,x(col)+37,y(t)+140};};
                const auto first=pad(col,t),second=pad(site.first,site.second);
                const auto relation=it->second==vias.at(site) ? NetRelation::Same : NetRelation::Different;
                if (track_conflict(square(cx,t),square(x(site.first)+delta,site.second),relation,&first,&second)) {
                    clear=false;break;
                }
            }
            if (!clear) continue;
            plan.via_offsets[it->first]=shift;
            if (self(self,std::next(it))) return true;
            plan.via_offsets.erase(it->first);
        }
        return false;
    };
    auto place=[&](auto&& self,size_t k)->bool {
        if (++attempts>16384) return false;
        if (k==gaps.size()) {
            std::map<std::pair<int,int>,int> patterns;
            for (auto c:plan.cuts) ++patterns[{m0_mask(c.track),c.center}];
            for (auto [key,n]:patterns) {
                auto [mask,c]=key;bool long_b=mask==256 && n==2;
                int edge=std::min(c,width-c);
                if (edge<228 && !(long_b && edge==171)) return false;
                for (auto [other,count]:patterns) if (other.first==mask && other.second<c) {
                    int gap=c-other.second;
                    if (!cm0_pair_ok(gap,long_b && count==2)) return false;
                }
            }
            if (exposed && !cm0b_plan_ok(plan,width)) return false;
            return offsets(offsets,vias.begin());
        }
        for (int center:gaps[k].choices) {
            plan.cuts.push_back({gaps[k].t,center});
            if (self(self,k+1)) return true;
            plan.cuts.pop_back();
        }
        return false;
    };
    plan.violations=!place(place,0);
    return plan;
}

}
