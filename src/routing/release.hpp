#pragma once
#include "routing/detail.hpp"
#include <algorithm>
#include <iterator>

namespace stdgen::routing_detail::release {

using Owners=std::vector<size_t>;
using Plans=std::vector<Owners>;
constexpr size_t max_owners=3;

// Keep a bounded antichain of sorted owner sets. If an alternative already
// frees every site needed so far, removing additional owners buys nothing.
inline void retain(Plans& plans,Owners owners) {
    if (owners.size()>max_owners) return;
    auto contains=[](const Owners& a,const Owners& b) {
        return std::includes(a.begin(),a.end(),b.begin(),b.end());
    };
    for (const auto& other:plans) if (contains(owners,other)) return;
    plans.erase(std::remove_if(plans.begin(),plans.end(),
        [&](const Owners& other){return contains(other,owners);}),plans.end());
    auto pos=std::lower_bound(plans.begin(),plans.end(),owners,[](const Owners& a,const Owners& b){
        return a.size()!=b.size() ? a.size()<b.size() : a<b;
    });
    plans.insert(pos,std::move(owners));
    if (plans.size()>32) plans.pop_back();
}

inline Plans combine(const Plans& prefixes,const Plans& group) {
    Plans next;
    for (const auto& prior:prefixes) for (const auto& option:group) {
        Owners merged;
        std::set_union(prior.begin(),prior.end(),option.begin(),option.end(),std::back_inserter(merged));
        retain(next,std::move(merged));
    }
    return next;
}

// Estimate removals across *all* terminals. A pad needs a continuous M0
// interval to another group or a VIA0 and an M1 exit. These are lower
// bounds only: the router must still realize every cut, contact and pin.
template<class Keepout>
Plans exits(const Tracks& grid,const Job& job,const Tracks::Bits& mandatory,
            const Owners& connected,Keepout keepout) {
    auto collect=[&](Owners& owners,Node n) {
        const auto k=grid.index(n);
        if (Tracks::has(grid.blocked,k) || Tracks::has(grid.occupied,k) || Tracks::has(mandatory,k))
            return false;
        for (size_t owner:connected) if (Tracks::has(keepout(owner),k)) {
            auto pos=std::lower_bound(owners.begin(),owners.end(),owner);
            if (pos==owners.end() || *pos!=owner) owners.insert(pos,owner);
            if (owners.size()>max_owners) return false;
        }
        return true;
    };
    Plans plans(1);
    for (const auto& group:job.contacts) {
        if (grid.expired()) return {};
        Plans options;
        std::set<Node> siblings;
        for (const auto& other:job.contacts) if (&group!=&other)
            for (auto n:other) siblings.insert({n.col,n.track,0});
        for (Node n:group) {
            Owners pad;
            if (!collect(pad,{n.col,n.track,0}) || !collect(pad,{n.col,n.track,1})) continue;
            for (int step:{-1,1}) {
                auto interval=pad;
                for (int x=n.col+(step>0);x>=0 && x<=grid.last;x+=step) {
                    if (x!=n.col && !collect(interval,{x,n.track,1})) break;
                    if (siblings.count({x,n.track,0})) {
                        auto direct=interval;
                        if (collect(direct,{x,n.track,0})) retain(options,std::move(direct));
                    }
                    if (grid.levels>3 && x%2==0 && n.track%2==0) {
                        auto exit=interval;
                        if (collect(exit,{x,n.track,2}) && collect(exit,{x,n.track,3}))
                            retain(options,std::move(exit));
                    }
                    if (!options.empty() && options.front().empty()) break;
                }
            }
            if (!options.empty() && options.front().empty()) break;
        }
        if (options.empty()) return {};
        if (!options.front().empty()) plans=combine(plans,options);
        if (plans.empty()) return {};
    }
    return plans;
}
} // namespace stdgen::routing_detail::release
