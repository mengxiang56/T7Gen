#pragma once
#include "tech/tsmc7/grid.hpp"
#include <map>
#include <optional>
#include <tuple>

namespace stdgen::n7 {
// Search continuous diffusion on both rows at once. Electrically identical
// fingers share one counter; each emitted gate still owns a distinct CDL MOS.
inline std::optional<Placement> paired_diffusion(const Cell& cell,bool rail_start=false) {
    using Key=std::tuple<std::string,std::string,std::string>;
    std::array<std::map<Key,std::vector<const Fet*>>,2> groups;
    std::map<std::string,int> balance;
    for (const auto& f:cell.devices) {
        auto ends=std::minmax(f.source,f.drain);
        groups[f.pmos][{f.gate,ends.first,ends.second}].push_back(&f);
        balance[f.gate]+=f.pmos ? 1 : -1;
    }
    if (balance["VDD"]+balance["VSS"]) return {};
    for (const auto& [gate,count]:balance)
        if (count && gate!="VDD" && gate!="VSS") return {};
    Placement order{{},{},0};
    // A single gate/diffusion class in each row has no ordering choices.
    // Walk it iteratively, including fingers written with reversed S/D.
    if (groups[0].size()==1 && groups[1].size()==1 &&
        std::get<0>(groups[0].begin()->first)==std::get<0>(groups[1].begin()->first)) {
        for (int polarity:{0,1}) {
            auto& row=polarity ? order.p : order.n;
            auto& fingers=groups[polarity].begin()->second;
            std::string tail=rail_start ? (polarity ? "VDD" : "VSS") : "";
            for (auto it=fingers.rbegin();it!=fingers.rend();++it) {
                const Fet& f=**it;
                bool flipped=tail.empty() ? !polarity : tail==f.source;
                if (!tail.empty() && tail!=(flipped ? f.source : f.drain)) return {};
                row.push_back({f,static_cast<int>(2*row.size()),flipped});
                tail=flipped ? f.drain : f.source;
            }
        }
        order.width=static_cast<int>(2*order.n.size());
        return order;
    }
    int states=0;
    auto walk=[&](auto&& self,const std::string& ntail,const std::string& ptail)->bool {
        if (order.n.size()*2==cell.devices.size()) return true;
        if (++states>4096) return false;
        for (auto& [nk,ns]:groups[0]) {
            if (ns.empty()) continue;
            const Fet& n=*ns.back();
            for (auto& [pk,ps]:groups[1]) {
                if (ps.empty()) continue;
                const Fet& p=*ps.back();
                if (n.gate!=p.gate) {
                    if (!local_short(n) || !local_short(p)) continue;
                    // Space the facing MP straps on split gates. At two pitches
                    // the 57 nm straps leave a 57 nm gap and the intervening
                    // tap can close an odd MP coloring cycle. Four pitches
                    // preserve the alternating strap phase on a rail run.
                    bool near_split=false;
                    for (size_t back=1;back<=3 && back<=order.n.size();++back) {
                        size_t i=order.n.size()-back;
                        near_split|=order.n[i].fet.gate!=order.p[i].fet.gate;
                    }
                    if (near_split) continue;
                }
                if ((rail_capacitor(p) && !local_short(n)) || (rail_capacitor(n) && !local_short(p))) continue;
                for (bool nf:{true,false}) for (bool pf:{false,true}) {
                    if ((!nf && n.source==n.drain) || (pf && p.source==p.drain)) continue;
                    if (!ntail.empty() && ntail!=(nf ? n.source : n.drain)) continue;
                    if (!ptail.empty() && ptail!=(pf ? p.source : p.drain)) continue;
                    int x=2*order.n.size();
                    order.n.push_back({n,x,nf});order.p.push_back({p,x,pf});
                    ns.pop_back();ps.pop_back();
                    if (self(self,nf ? n.drain : n.source,pf ? p.drain : p.source)) return true;
                    ns.push_back(&n);ps.push_back(&p);
                    order.n.pop_back();order.p.pop_back();
                    if (states>4096) return false;
                }
            }
        }
        return false;
    };
    if (!walk(walk,rail_start ? "VSS" : "",rail_start ? "VDD" : "")) return {};
    order.width=2*order.n.size();
    return order;
}
}
