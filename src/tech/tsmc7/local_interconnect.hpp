#pragma once
#include "tech/tsmc7/access.hpp"
#include <map>
#include <stdexcept>

namespace stdgen::n7 {
inline bool rail(const std::string& net) { return net=="VDD" || net=="VSS"; }

inline std::map<int,std::string> stripe(const std::vector<Placed>& devices) {
    std::map<int,std::string> columns;
    for (const auto& device : devices) {
        const auto& f=device.fet;
        const std::string nets[]={device.flipped ? f.source : f.drain, f.gate,
                                  device.flipped ? f.drain : f.source};
        for (int i=0;i<3;++i) {
            auto [it,added]=columns.emplace(device.x+i,nets[i]);
            if (!added && it->second!=nets[i]) throw std::runtime_error("H240 diffusion sharing conflict");
        }
    }
    return columns;
}

// Select one interior continuous MD through a one-site central CMD aperture.
// A signal can approach from the same MD or from the adjacent OD end over
// a 57 x 22 nm MP. The latter crosses a PODE only, never an active gate.
inline void select_signal_bridge(Placement& row,int requested=-1) {
    const auto lower=stripe(row.n), upper=stripe(row.p);
    for (int distance:{2,0}) for (int c=2;c<row.width;c+=2) {
        if (requested>=0 && c!=requested) continue;
        for (bool top:{false,true}) {
            const auto& band=top ? upper : lower;
            const auto& opposite=top ? lower : upper;
            auto target=opposite.find(c);
            if (target==opposite.end() || rail(target->second)) continue;
            for (int source=c-distance;source<=c+distance;source+=4) {
                auto end=band.find(source);
                if (end==band.end() || end->second!=target->second) continue;
                if (distance) {
                    const int gate=(source+c)/2;
                    if (band.count(c) || band.count(gate) || opposite.count(gate)) continue;
                    bool close=false;
                    for (int g:RailGateRuns(top ? row.p:row.n).straps)
                        if (std::abs(g-gate)<=2) close=true;
                    if (close) continue;
                }
                if (contact_window({},last_column(row),c).conflicts) continue;
                row.md_bridge=c;
                row.bridge_source_n=top ? c:source;
                row.bridge_source_p=top ? source:c;
                return;
            }
        }
    }
}
}
