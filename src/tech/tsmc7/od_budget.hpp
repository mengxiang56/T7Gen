#pragma once
#include "tech/tsmc7/layout.hpp"

namespace stdgen::n7 {
inline std::pair<int,int> od_edge_setbacks(const RowGeometry& g,int w,int bottom) {
    int left=w,right=w;
    for (const auto& b:g.boxes) if (b.layer==6 && b.mask==0 && b.bottom==bottom) {
        left=std::min(left,b.left);
        right=std::min(right,w-b.right);
    }
    return {left,right};
}

// Keep the first-stripe population in the placement search alongside
// layouts with a one-pitch recess. Both use the same printed checks.
inline bool first_stripe_edges(const RowGeometry& g,int w) {
    for (int y:{64,340})
        if (od_edge_setbacks(g,w,y)!=std::make_pair(edge_od,edge_od)) return false;
    return true;
}

using OdIntervals=std::vector<std::pair<int,int>>;

// On the two 38 nm H240 logic bands the facing OD edges are exactly
// 100 nm apart. A short horizontal projection creates PODE_GATE_1CPP
// (H240.OD.S.1.11/.12). Resolve its two external flanks within this
// cell so a neighbor is never needed to supply the missing diffusion.
inline bool projected_od_flanks_ok(const OdIntervals& lower,const OdIntervals& upper) {
    for (auto start:{&lower,&upper}) {
        const auto& end=start==&lower ? upper:lower;
        size_t j=0;
        for (size_t i=0;i<start->size();++i) {
            const auto [a,b]=(*start)[i];
            while (j<end.size() && end[j].second<=a) ++j;
            if (j==end.size()) break;
            const auto [c,d]=end[j];
            const int projection=d-a;
            if (c>=a || d>=b || projection<=0 || projection>22) continue;
            if (!i || j+1==end.size()) return false;
            const int left=a-(*start)[i-1].second,right=end[j+1].first-d;
            if (std::max(left,right)>326 || std::min(left,right)>98) return false;
        }
    }
    return true;
}

// Use the 122 x 38 nm FILL3 diffusion geometry (two PODE ends).
// Keep the centre gate floating on both halves of the device row.
inline std::array<OdIntervals,2> tile_od(RowGeometry& local,const Placement& row) {
    int w=width(row);
    std::array<OdIntervals,2> bands;
    for (bool high:{false,true}) {
        int base=high?340:64;
        std::vector<std::pair<int,int>> islands;
        for (auto b:local.boxes) if (b.layer==6 && b.bottom==base)
            islands.emplace_back(b.left,b.right);
        std::sort(islands.begin(),islands.end());
        int left=0;
        auto fill=[&](int stop,bool boundary) {
            for (int gate=57;gate+2*pitch+8<=stop;gate+=pitch) {
                int gap_limit=left && !boundary ? 554 : recessed_od;
                if (stop-left<=gap_limit) break;
                int a=gate-8,b=gate+2*pitch+8;
                if (a<left+(left?92:0) || (!boundary && b>stop-92)) continue;
                // A metal/poly contact on either half of the central gate
                // would turn a filler gate into an active circuit device.
                const int mid=gate+pitch;
                auto active=[&](const Placed& d){return x(d.x+1)==mid;};
                if (std::any_of(row.p.begin(),row.p.end(),active) ||
                    std::any_of(row.n.begin(),row.n.end(),active)) continue;
                if (std::any_of(local.boxes.begin(),local.boxes.end(),[&](const Rectangle& box) {
                    return box.layer==84 && box.mask==2 && box.left<mid+8 && mid-8<box.right;
                })) continue;
                local.box(6,0,a,base,b,base+76);
                for (int x0:{gate,gate+2*pitch}) local.box(206,28,x0-8,base,x0+8,base+76);
                left=b;
            }
        };
        for (auto [a,b]:islands) {fill(a,false);left=b;}
        fill(w,true);
        auto& printed=bands[high];
        for (const auto& b:local.boxes)
            if (b.layer==6 && b.mask==0 && b.bottom==base) printed.emplace_back(b.left,b.right);
        std::sort(printed.begin(),printed.end());
    }
    return bands;
}

inline bool budget_od(RowGeometry& local,const Placement& row,std::string& failure) {
    for (const auto& b:local.boxes) if (b.layer==6 && b.mask==0 &&
        ((b.bottom!=64 && b.bottom!=340) || b.top-b.bottom!=76)) {
        failure="OD must occupy a 38 nm H240 logic band";
        return false;
    }
    const auto bands=tile_od(local,row);
    const int w=width(row);
    for (bool high:{false,true}) {
        const int base=high ? 340 : 64;
        const auto& printed=bands[high];
        auto marked=[&](int a,int b) {
            return std::any_of(local.boxes.begin(),local.boxes.end(),[&](const Rectangle& box) {
                return box.layer==206 && box.mask==28 && box.left==a && box.right==b &&
                       box.bottom==base && box.top==base+76;
            });
        };
        int end=0;
        for (auto [lo,hi]:printed) {
            if (!marked(lo,lo+16) || !marked(hi-16,hi)) {
                failure="OD end lacks an 8 x 38 nm PODE";
                return false;
            }
            if (end ? (lo-end<92 || lo-end>554) : !logic_od_edge(lo)) {
                failure="OD band_y_nm="+std::to_string(base/2)+" gap_nm="+
                    std::to_string((lo-end)/2.0)+" at_x_nm="+std::to_string(end/2.0);
                return false;
            }
            end=std::max(end,hi);
        }
        if (printed.empty() || !logic_od_edge(w-end)) {
            failure="OD right band_y_nm="+std::to_string(base/2)+" edge_x_nm="+
                std::to_string(end/2.0)+" setback_nm="+std::to_string((w-end)/2.0);
            return false;
        }
    }
    if (!projected_od_flanks_ok(bands[0],bands[1])) {
        failure="100 nm facing OD with short projection lacks the 163/49 nm flanks";
        return false;
    }
    return true;
}
// A wide gap in the raw device list can be printed with isolated FILL3
// tiles. Use the quick raw bound only when it proves that no fill is needed.
inline int long_od_gaps(const Placement& p) {
    const int raw=unfilled_od_gaps(p);
    if (!raw) return 0;
    RowGeometry g;
    draw_od(g,stripe(p.n),stripe(p.p));
    std::string failure;
    return budget_od(g,p,failure) ? 0 : raw;
}

}
