#pragma once
#include "core.hpp"
#include <algorithm>
#include <set>

namespace stdgen::n7 {
// Coordinates in half nm. Col 0 is the first source/drain contact;
// odd columns are gates, even columns carry M1 and VIA0.
inline bool local_short(const Fet& fet) { return fet.source==fet.drain && fet.drain==fet.gate; }
// Both rail taps are needed when the gate is a signal. Only a three-terminal
// local_short above permits an MP strap between that gate and the diffusions.
inline bool own_rail_diffusions(const Fet& f) {
    return f.source==f.drain && f.source==(f.pmos ? "VDD" : "VSS");
}
// A rail-to-rail capacitor has both diffusions on its own rail. Its gate
// needs a continuous poly connection to a local MP strap in the other row.
inline bool rail_capacitor(const Fet& f) {
    return own_rail_diffusions(f) && f.gate==(f.pmos ? "VSS" : "VDD");
}
inline bool supply_gates_connected(const Placement& placement) {
    for (const auto* row:{&placement.n,&placement.p}) {
        const auto& other=row==&placement.n ? placement.p : placement.n;
        for (const auto& d:*row) if (rail_capacitor(d.fet)) {
            if (std::none_of(other.begin(),other.end(),[&](const Placed& neighbor) {
                return neighbor.x==d.x && neighbor.fet.gate==d.fet.gate && local_short(neighbor.fet);
            })) return false;
        }
    }
    return true;
}
// Abutting 22 nm MP straps merge into an overlong stripe and fully cover
// the intervening MD. Keep alternating straps as rail anchors and connect
// intervening gates to a central anchor on M0. Other diffusion contacts keep their rail taps.
struct RailGateRuns {
    std::vector<std::vector<int>> runs;
    std::set<int> straps;
    explicit RailGateRuns(const std::vector<Placed>& row) {
        std::set<int> rail;
        for (const auto& d:row) if (local_short(d.fet)) {
            straps.insert(d.x+1);
            if (d.fet.gate==(d.fet.pmos ? "VDD" : "VSS")) rail.insert(d.x+1);
        }
        for (auto it=rail.begin();it!=rail.end();) {
            std::vector<int> run{*it++};
            while (it!=rail.end() && *it==run.back()+2) {
                if (run.size()%2) straps.erase(*it);
                run.push_back(*it++);
            }
            if (run.size()>1) {
                std::vector<int> taps{run[2*(run.size()/4)]};
                for (size_t i=1;i<run.size();i+=2) taps.push_back(run[i]);
                runs.push_back(std::move(taps));
            }
        }
    }
};
// VC.S.1 / VC.S.1.1 in half-nanometre units, independent of net or mask.
inline bool contact_conflict(int dx,int dy) {
    return std::max(dx,dy)<74 && (std::min(dx,dy)<21 || dx*dx+dy*dy<52*52);
}
constexpr int pitch = 114, height = 480;
inline int x(int column) { return pitch + column * (pitch / 2); }
inline int width(const Placement& p) {
    // One site for each aligned gate pair and one for each boundary PODE.
    return (p.width / 2 + 2 + int(p.extra_routing_site)) * pitch;
}
// H240.OD.S.1.10 limits a horizontal OD gap to 277 nm. At an MY
// abutment the clearance from the OD edge to the boundary occurs twice.
inline int unfilled_od_gaps(const Placement& p) {
    int violations=0;
    for (const auto* row : {&p.n,&p.p}) {
        std::vector<int> columns;
        for (const auto& d:*row) columns.push_back(d.x);
        if (columns.empty()) continue;
        std::sort(columns.begin(),columns.end());
        int left=x(columns.front())-65,right=x(columns.back()+2)+65;
        violations+=(2*left>554)+(2*(width(p)-right)>554);
        for (size_t i=1;i<columns.size();++i)
            violations+=x(columns[i])-x(columns[i-1]+2)-130>554;
    }
    return violations;
}
// A logic OD terminates on an 8 nm PODE, on the first or second PO
// stripe from prBoundary. The 138.5 nm tap contour uses a different OD
// environment. Do not admit it as a functional row termination.
constexpr int edge_od = pitch/2-8;
constexpr int recessed_od = edge_od+pitch;
inline bool logic_od_edge(int setback) {
    return setback==edge_od || setback==recessed_od;
}
// Necessary condition for the greedy right FILL3 chain. Each complete
// tile advances three sites. The opposite band may block a centre gate.
template<class Coordinate>
auto right_fill_reachable(const Coordinate& last,const Coordinate& opposite,const Coordinate& boundary) {
    return last<0 || opposite>=last+6 || (boundary-last)%6<=2;
}
inline int last_column(const Placement& p) { return (width(p) / pitch - 2) * 2; }
// Continue the shortened CMD stripe to the nearest cell edge. A one-site
// interior notch produces two facing CMD edges only 57 nm apart.
inline std::pair<int,int> inner_columns(const Placement& p) {
    const int last=last_column(p);
    return 2*p.inner_access_col<=last ? std::make_pair(0,p.inner_access_col)
                                      : std::make_pair(p.inner_access_col,last);
}
// The shared router stores Point::y as 18 times the logical track index.
inline int y(int track) { return 40 + 40 * track; }
inline int m0_mask(int track) { return (track / 2) % 2 ? 256 : 255; }
inline int m1_mask(int column) { return (column / 2) % 2 ? 255 : 256; }
}
