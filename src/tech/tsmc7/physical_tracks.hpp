#pragma once
#include "tech/tsmc7/local_interconnect.hpp"
#include "tech/tsmc7/multirow.hpp"
#include "tech/tsmc7/via0_patterns.hpp"
#include <cstdlib>
namespace stdgen::n7 {
// The graph and the writer use the same half-nanometre rectangles. Logical
// layer 1 is M0; an even layer between two metals is their physical cut.
inline int global_track(int row,int local) {return 12*row+(row%2 ? 10-local : local);}
inline int local_track(int track) {int r=track/12;return r%2 ? 10-track%12 : track%12;}
inline bool signal_track(int t) {
    int v=local_track(t);
    return v==2 || v==4 || v==6 || v==8;
}
// Native M3 axes are on 88 half-nm multiples, with mask 315 at x=0.
// At a common site origin of zero, M1 mask 255 occupies odd multiples
// of 114. The M1-only writer normally uses the other global phase.
// Exchange the two colour names together (including coloured VIA1),
// leaving every same/different pair and every coordinate unchanged.
inline void align_vertical_masks(RowGeometry& g) {
    if (std::none_of(g.boxes.begin(),g.boxes.end(),[](const Rectangle& b){return b.layer==33;})) return;
    for (const auto& b:g.boxes) if (b.layer==31 && (b.mask==255 || b.mask==256)) {
        const int axis=b.left+b.right;
        if (axis%(2*pitch)) continue;
        if (b.mask==(axis/(2*pitch)%2 ? 255:256)) return;
        for (auto& box:g.boxes) if ((box.layer==31 || box.layer==51) && (box.mask==255 || box.mask==256))
            box.mask=511-box.mask;
        return;
    }
}
inline bool legal_m1_length(int span) {
    // Geometry units are half nm. For a 37 nm M1 the non-minimum
    // pitch length is from the discrete list or at least 180 nm.
    return span==120 || span==160 || span==200 || span==240 || span==280 || span>=360;
}
inline Rectangle footprint(int col,int t,int z,int w,int h) {
    int cx=x(col),cy=y(t),l=0,m=0,hx=0,hy=0;
    // M3 uses a 44 nm vertical pitch and M4/M5 a 76 nm pitch.
    // A cut uses the intersection of the two adjoining metal axes.
    auto snap=[](int center,int pitch,int limit) {
        return std::clamp((center+pitch/2)/pitch,1,std::max(1,(limit-pitch/2)/pitch))*pitch;
    };
    if (z>=6 && z<=8) cx=snap(cx,88,w);
    if (z>=8 && z<=10) cy=snap(cy,152,h);
    if (z>=10) cx=snap(cx,152,w);
    switch(z) {
    case 0: l=179;m=(col%2 ? 270:250);hx=hy=16;break;
    case 1: l=180;m=m0_mask(local_track(t));hx=29;hy=20;break;
    case 2: l=159;m=250;hx=hy=20;break;
    case 3: l=31;m=m1_mask(col);hx=37;hy=100;break; // audited 100 nm short M1
    case 4: l=51;m=m1_mask(col);hx=hy=20;break;
    case 5: l=32;m=(cy/80)%2 ? 255:256;hx=184;hy=20;break;
    case 6: l=52;m=290;hx=hy=20;break;
    case 7: l=33;m=(cx/88)%2 ? 316:315;hx=24;hy=174;break;
    case 8: l=53;m=330;hx=hy=20;break;
    case 9: l=34;m=330;hx=396;hy=38;break;
    case 10: l=54;m=350;hx=hy=38;break;
    case 11: l=35;m=360;hx=38;hy=396;break;
    default: throw std::invalid_argument("invalid H240 routing level");
    }
    // Slide minimum-area pads inwards at a cell edge; clipping would
    // leave a legal via standing on an undersized conductor.
    if (z>=3 && z%4==1 && w>=2*hx) cx=std::clamp(cx,hx,w-hx);
    if (z>=3 && z%4==3 && h>=2*hy) cy=std::clamp(cy,hy,h-hy);
    return {l,m,std::max(0,cx-hx),std::max(0,cy-hy),std::min(w,cx+hx),std::min(h,cy+hy)};
}
// Produce the same merged stripes for the writer, access windows and
// partial-route diagnostics. Different nets are never merged here.
inline std::vector<Rectangle> routed_metals(const NetRoute& route,int w,int h) {
    std::set<std::tuple<int,int,int>> sites;
    for (auto [a,b]:route.edges) for (auto pt:{a,b}) if (pt.z>2)
        sites.emplace(pt.col,pt.z,pt.y/18);
    std::vector<Rectangle> boxes;
    for (auto [col,z,t]:sites) {
        auto b=footprint(col,t,z,w,h);
        if (z==3 && !boxes.empty()) {
            auto& last=boxes.back();
            if (last.layer==31 && last.left==b.left && last.top>=b.bottom) {
                last.top=std::max(last.top,b.top);
                continue;
            }
        }
        boxes.push_back(b);
    }
    return boxes;
}
enum class NetRelation { Unknown, Same, Different };

// CELL.VIA0.S.1: a narrow M1 covers the via, with centre lines within
// 5 nm and at least 12.5 nm of parallel projection (units are half nm).
inline bool centered_via0(const Rectangle& cut,const Rectangle* m1) {
    return m1 && m1->layer==31 && m1->right-m1->left<=80 &&
        m1->left+7<=cut.left && m1->right-7>=cut.right &&
        std::abs((m1->left+m1->right)-(cut.left+cut.right))<=20 &&
        std::min(m1->top,cut.top)-std::max(m1->bottom,cut.bottom)>=25;
}
inline bool m2_corner_conflict(int dx,int dy,bool same_mask) {
    // M2.S.5 and M2.CS.6.1 corner-projected spacing, in half nm.
    const int spacing=same_mask ? 200 : 120;
    return dx>=0 && dy>=0 && dx<spacing && dy<spacing;
}
// Within a net only the ends of the merged runs are physical corners.
// Pads along a continuous M2 wire may overlap pads on its own track.
inline bool legal_m2_corners(std::vector<Rectangle> bars) {
    std::sort(bars.begin(),bars.end(),[](const Rectangle& a,const Rectangle& b){
        return std::tie(a.bottom,a.left)<std::tie(b.bottom,b.left);
    });
    size_t count=0;
    for (auto b:bars) {
        if (count && bars[count-1].bottom==b.bottom && bars[count-1].right>=b.left)
            bars[count-1].right=std::max(bars[count-1].right,b.right);
        else bars[count++]=b;
    }
    for (size_t i=0;i<count;++i) for (size_t j=i;j>0;) {
        const auto& a=bars[i];
        const auto& b=bars[--j];
        const int dy=a.bottom-b.top;
        if (dy>=200) break;
        if (m2_corner_conflict(std::max(a.left-b.right,b.left-a.right),dy,a.mask==b.mask)) return false;
    }
    return true;
}
inline bool track_conflict(const Rectangle& a,const Rectangle& b,
                           NetRelation relation=NetRelation::Unknown,
                           const Rectangle* m1a=nullptr,const Rectangle* m1b=nullptr) {
    if (a.layer!=b.layer) return false;
    int dx=std::max(a.left-b.right,b.left-a.right);
    int dy=std::max(a.bottom-b.top,b.bottom-a.top);
    if (a.layer==180) return dy<0 && dx<56; // leave a complete M0 cut
    if (a.layer==179) return contact_conflict(dx,dy);
    if (a.layer==159 || (a.layer>=51 && a.layer<=54)) {
        int distance=(a.layer==51 && a.mask==b.mask) || a.layer==52 ? 188:100;
        auto square=[](const Rectangle& cut){return cut.right-cut.left==40 && cut.top-cut.bottom==40;};
        // SVIA0 in H240. Directional rules use signed edge gaps and
        // strict PRL windows. Require both covering stripes for the newly
        // admitted corner case; unknown connectivity retains its old halo.
        auto covered=[](const Rectangle& cut,const Rectangle* pad) {
            return centered_via0(cut,pad) && pad->bottom<=cut.bottom && cut.top<=pad->top;
        };
        if (a.layer==159 && square(a) && square(b) && relation!=NetRelation::Unknown &&
            (dx<0 || dy<0 || (covered(a,m1a) && covered(b,m1b)))) {
            bool same=relation==NetRelation::Same;
            if (dy<40 && dx>=0 && dx<(same ? 64 : 84)) return true;
            if (!same && dx<52 && dy>=0 && dy<88) return true;
            int radial=same && dx<0 && centered_via0(a,m1a) && centered_via0(b,m1b) ? 40 : 64;
            int gx=std::max(0,dx),gy=std::max(0,dy);
            return gx<radial && gy<radial && gx*gx+gy*gy<radial*radial;
        }
        // VIA1 axis-facing exceptions retain the existing mask restrictions.
        // Unknown ownership, corners, bars and higher cuts keep their old halo.
        if ((a.layer==51 && a.mask!=b.mask &&
             (a.mask==255 || a.mask==256) && (b.mask==255 || b.mask==256)) &&
            square(a) && square(b)) {
            if (dx>=0 && dy<0) {
                if (relation==NetRelation::Different) distance=84;
                if (relation==NetRelation::Same) distance=74;
            }
            if (dy>=0 && dx<0) {
                if (relation==NetRelation::Different) distance=88;
            }
        }
        int gx=std::max(dx,0),gy=std::max(dy,0);
        return gx<distance && gy<distance && gx*gx+gy*gy<distance*distance;
    }
    if (a.layer==32 && m2_corner_conflict(dx,dy,a.mask==b.mask)) return true;
    if (a.layer==32 && a.mask==b.mask && dx<0) {
        if (dy<280 && dy!=120 && dy!=124 && dy!=128) return true;
        for (auto range:{std::pair<int,int>{374,438},{514,598},{674,758}})
            if (dy>=range.first && dy<=range.second) return true;
    }
    if (a.mask==b.mask && (a.layer==31 || a.layer==32)) {
        if ((a.layer==31 && dx<0 && dy<240) || (a.layer==32 && dy<0 && dx<232)) return true;
    }
    int gap=a.layer>=34 && a.layer<=35 ? 76:40;
    return dx<gap && dy<gap;
}
inline Placement row_view(const Placement& p,int r) {
    Placement out{{},{},p.width};
    for (auto* band:{&p.n,&p.p}) for (auto device:*band) if (device.row==r) {
        device.row=0;
        (device.fet.pmos ? out.p : out.n).push_back(std::move(device));
    }
    out.plan_contacts=p.plan_contacts;
    out.gate_strap_access=p.plan_contacts;
    if (p.plan_contacts && p.signal_bridge_row==r && p.fixed_cpo.empty()) select_signal_bridge(out,p.md_bridge);
    return out;
}
// Project only the M0 ownership and transistor landings. All metal above
// M0, including each cross-row wire, is printed in absolute coordinates.
inline std::vector<NetRoute> device_access(const std::vector<NetRoute>& routes,int row) {
    std::vector<NetRoute> local;
    auto in_row=[&](const Point& p){return p.y/18/12==row;};
    auto map=[](Point p) {p.y=18*local_track(p.y/18);return p;};
    for (const auto& net:routes) {
        NetRoute n{net.name,{},{},{0,0,-1}};
        for (auto pt:net.terminals) if (in_row(pt)) n.terminals.push_back(map(pt));
        for (const auto& [a,b]:net.edges) {
            if (!in_row(a) || !in_row(b) || a.z>2 || b.z>2) continue;
            n.edges.emplace_back(map(a),map(b));
        }
        if (!n.edges.empty() || !n.terminals.empty()) local.push_back(std::move(n));
    }
    return local;
}
}
