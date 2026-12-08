#pragma once
#include "tech/tsmc7/layout.hpp"

namespace stdgen::n7 {
// Use the 122 x 38 nm FILL3 diffusion geometry (two PODE ends).
// Keep the centre gate floating on both halves of the device row.
inline bool budget_od(RowGeometry& local,const Placement& row,std::string& failure) {
    int w=width(row);
    for (bool high:{false,true}) {
        int base=high?340:64;
        std::vector<std::pair<int,int>> islands;
        for (auto b:local.boxes) if (b.layer==6 && b.bottom==base)
            islands.emplace_back(b.left,b.right);
        std::sort(islands.begin(),islands.end());
        int left=0;
        auto fill=[&](int stop,bool boundary) {
            for (int gate=57;gate+2*pitch+8<=stop;gate+=pitch) {
                int gap_limit=left && !boundary ? 554 : 49;
                if (stop-left<=gap_limit) break;
                int a=gate-8,b=gate+2*pitch+8;
                if (a<left+(left?92:0) || (!boundary && b>stop-92)) continue;
                // A metal/poly contact on either half of the central gate
                // would turn a filler gate into an active circuit device.
                const int mid=gate+pitch;
                auto active=[&](const Placed& d){return x(d.x+1)==mid;};
                if (std::any_of(row.p.begin(),row.p.end(),active) ||
                    std::any_of(row.n.begin(),row.n.end(),active)) continue;
                local.box(6,0,a,base,b,base+76);
                for (int x0:{gate,gate+2*pitch}) local.box(206,28,x0-8,base,x0+8,base+76);
                left=b;
            }
        };
        for (auto [a,b]:islands) {fill(a,false);left=b;}
        fill(w,true);
        std::vector<std::pair<int,int>> printed;
        for (const auto& b:local.boxes)
            if (b.layer==6 && b.mask==0 && b.bottom==base) printed.emplace_back(b.left,b.right);
        std::sort(printed.begin(),printed.end());
        int end=0;
        for (auto [lo,hi]:printed) {
            if (lo-end>(end ? 554 : 49)) {
                failure="OD band_y_nm="+std::to_string(base/2)+" gap_nm="+
                    std::to_string((lo-end)/2.0)+" at_x_nm="+std::to_string(end/2.0);
                return false;
            }
            end=std::max(end,hi);
        }
        if (printed.empty() || w-end>49) {
            failure="OD right band_y_nm="+std::to_string(base/2)+" edge_x_nm="+
                std::to_string(end/2.0)+" setback_nm="+std::to_string((w-end)/2.0);
            return false;
        }
    }
    return true;
}
}
