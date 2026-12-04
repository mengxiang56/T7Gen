#pragma once
#include "grid.hpp"
#include <array>
#include <limits>
#include <set>
#include <tuple>

namespace stdgen::n7 {
// Choose the central CMD contour after assigning transistor contacts. States
// are full cut, lower MD extended, upper MD extended, or continuous MD.
// Each internal step must continue for two sites (114 nm). A continuous MD
// is selected only before routing, when the two diffusion nets are identical.
struct ContactWindow {
    std::vector<int> sites;
    int conflicts=0;
};
inline ContactWindow contact_window(const std::vector<const NetRoute*>& routes,int last,int bridge) {
    int count=last/2+1;
    std::vector<int> needed(count),blocked(count);
    for (auto net:routes) for (const auto& p:net->terminals) {
        int track=p.y/18;
        if (track!=4 && track!=6) continue;
        int bit=track==4 ? 1 : 2;
        if (p.col%2==0) needed[p.col/2]|=bit;
        else {
            blocked[p.col/2]|=bit;
            blocked[p.col/2+1]|=bit;
        }
    }
    // DP uses two age states for each contour; the first and last runs may
    // end at the cell boundary, like the original edge-extension primitive.
    constexpr int inf=std::numeric_limits<int>::max()/4;
    // A 57 nm CMD opening needs exactly 16 nm of parallel run between
    // its facing edges (H240.CMD.S.7). Opposite MD extensions give this
    // overlap. Try both phases jointly with gate contacts and cut length.
    auto solve=[&](int left) {
        std::array<int,8> cost;
        cost.fill(inf);
        std::vector<std::array<int,8>> parent(count);
        int weight=4*count+1;
        for (int i=0;i<count;++i) {
            std::array<int,8> next;
            next.fill(inf);
            for (int state=0;state<4;++state) {
                if ((state==3)!=(2*i==bridge)) continue;
                if (bridge>=0 && ((2*i==bridge-2 && state!=left) ||
                                  (2*i==bridge+2 && state!=3-left))) continue;
                int violations=bool(needed[i]&~state)+bool(blocked[i]&state);
                int increment=weight*violations+int(state!=0);
                if (!i) {next[state*2+int(state!=0)]=increment;continue;}
                for (int prev=0;prev<8;++prev) if (cost[prev]!=inf) {
                    int old=prev/2;
                    bool changed=old!=state;
                    int penalty=0;
                    // A shortened stripe ending at a continuous MD has a
                    // free end. Its one-site terminal run has no facing notch.
                    if (changed && !(prev%2) && old!=3 && !(state==3 && old!=0)) ++penalty;
                    if (changed && (old^state)==3 && old!=3 && state!=3) ++penalty;
                    int to=2*state+int(!changed || old==3);
                    int val=cost[prev]+increment+int(changed)+weight*penalty;
                    if (val<next[to]) {next[to]=val;parent[i][to]=prev;}
                }
            }
            cost=next;
        }
        if (count>1) cost[0]+=weight;
        int end=std::min_element(cost.begin(),cost.end())-cost.begin();
        const int total=cost[end];
        ContactWindow out{std::vector<int>(count),total/weight};
        for (int i=count-1;i>=0;--i) {
            out.sites[i]=end/2;
            if (i) end=parent[i][end];
        }
        return std::make_pair(total,std::move(out));
    };
    auto selected=solve(1);
    if (bridge>=0) {
        auto other=solve(2);
        if (other.first<selected.first) selected=std::move(other);
        if (bridge==0 || bridge==last) ++selected.second.conflicts;
    }
    return selected.second;
}
// The 16 nm square diffusion vias must admit a two-mask coloring. Short
// edge projections use the G0 space rule, diagonal pairs the corner rule.
inline bool diffusion_vias_colorable(const std::vector<const NetRoute*>& routes) {
    std::set<std::pair<int,int>> coords;
    for (auto net:routes) for (auto pt:net->terminals)
        if (!(pt.col%2)) coords.emplace(x(pt.col),y(pt.y/18));
    std::vector<std::pair<int,int>> vias(coords.begin(),coords.end());
    std::vector<int> color(vias.size(),-1);
    for (size_t start=0;start<vias.size();++start) {
        if (color[start]>=0) continue;
        color[start]=0;
        std::vector<size_t> stack{start};
        while (!stack.empty()) {
            auto i=stack.back();stack.pop_back();
            for (size_t j=0;j<vias.size();++j) if (i!=j) {
                int dx=std::abs(vias[i].first-vias[j].first)-32;
                int dy=std::abs(vias[i].second-vias[j].second)-32;
                bool linked=std::min(dx,dy)<48 ? std::max(dx,dy)<184 : dx*dx+dy*dy<182*182;
                if (!linked) continue;
                if (color[j]==color[i]) return false;
                if (color[j]<0) {color[j]=1-color[i];stack.push_back(j);}
            }
        }
    }
    return true;
}
// H240 VG/VD clearance. All coordinates use the same half-nm units as
// the GDS writer. Rail contacts are 20 nm square; signal contacts are 16.
inline bool contacts_clear(const Placement& p,const std::vector<NetRoute>& routes) {
    std::set<std::tuple<int,int,int>> holes;
    std::set<int> tapped_gates;
    for (const auto& net:routes) for (auto pt:net.terminals) {
        if (pt.col%2 && !tapped_gates.insert(pt.col).second) return false;
        holes.emplace(x(pt.col),y(pt.y/18),16);
    }
    for (bool high:{false,true}) {
        const auto& row=high ? p.p : p.n;
        std::set<int> supply,strapped;
        for (int gate:RailGateRuns(row).straps) strapped.insert(gate+1);
        for (const auto& d:row) {
            const auto* rail=high ? "VDD" : "VSS";
            if ((d.flipped ? d.fet.source : d.fet.drain)==rail) supply.insert(d.x);
            if ((d.flipped ? d.fet.drain : d.fet.source)==rail) supply.insert(d.x+2);
        }
        for (int c:supply) if (!strapped.count(c)) holes.emplace(x(c),high ? 446 : 34,20);
    }
    for (auto i=holes.begin();i!=holes.end();++i) {
        auto [ax,ay,ar]=*i;
        for (auto j=std::next(i);j!=holes.end();++j) {
            auto [bx,by,br]=*j;
            if (bx-ax-ar-20>=74) break; // Remaining centers are farther right.
            int dx=bx-ax-ar-br,dy=std::abs(ay-by)-ar-br;
            if (dx>=74 || dy>=74) continue;
            if (std::min(dx,dy)<21) return false;
            if (dx*dx+dy*dy<52*52) return false;
        }
    }
    return true;
}
}
