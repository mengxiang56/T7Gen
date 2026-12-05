#pragma once
#include "layout.hpp"
#include "physical_tracks.hpp"

namespace stdgen::n7 {
inline int row_coordinate(int r,int v) {return r*height+(r%2 ? height-v:v);}

// Open only the facing transistor gates. For a vacant facing band its PO
// inherits the opposite band's gate unless an actual CPO separates them.
inline std::vector<std::vector<int>> gate_windows(const Placement& p,int rows) {
    std::vector<std::vector<int>> windows(rows+1);
    for (int r=1;r<rows;++r) {
        std::map<int,std::string> ends[2];
        for (int i=0;i<2;++i) {
            auto row=row_view(p,r-1+i);
            auto& face=r%2 ? row.p : row.n;
            auto& far=r%2 ? row.n : row.p;
            for (const auto* band:{&far,&face}) for (const auto& d:*band)
                ends[i][d.x+1]=d.fet.gate;
        }
        for (const auto& [col,net]:ends[0])
            if (ends[1].count(col) && ends[1].at(col)==net) windows[r].push_back(x(col));
    }
    return windows;
}

inline void append_device_row(RowGeometry& out,const RowGeometry& local,int r,
                              const std::vector<std::vector<int>>& windows,
                              const std::vector<std::array<int,4>>& fixed={}) {
    if (r==0) for (auto b:fixed) out.box(17,11,b[0],b[1],b[2],b[3]);
    for (const auto& b:local.boxes) {
        if (b.layer==108 || (!fixed.empty() && b.layer==17 && b.mask==11)) continue;
        int low=row_coordinate(r,b.bottom),high=row_coordinate(r,b.top);
        if (b.layer==17 && b.mask==11 && (b.bottom+b.top==0 || b.bottom+b.top==2*height)) {
            const int edge=(low+high)/(2*height);
            int start=b.left;
            for (int center:windows[edge]) {
                if (start<center-57) out.box(17,11,start,low,center-57,high);
                start=center+57;
            }
            if (start<b.right) out.box(17,11,start,low,b.right,high);
        } else out.box(b.layer,b.mask,b.left,low,b.right,high);
    }
}

// Subtract the printed cut rectangles along the axis of each grating stripe.
// Both CMD masks cover the entire width of every MD stripe they cut.
using Span=std::pair<int,int>;
inline std::vector<Span> conducting_spans(const RowGeometry& g,int layer,int axis) {
    std::vector<Span> raw,cuts,segments;
    for (const auto& b:g.boxes) if (b.layer==layer && b.left<axis && axis<b.right) {
        if (b.mask==0) raw.emplace_back(b.bottom,b.top);
        else if ((layer==17 && b.mask==11) || (layer==84 && (b.mask==20 || b.mask==160)))
            cuts.emplace_back(b.bottom,b.top);
    }
    std::sort(raw.begin(),raw.end());std::sort(cuts.begin(),cuts.end());
    for (auto [lo,hi]:raw) {
        if (!segments.empty() && lo<=segments.back().second)
            segments.back().second=std::max(hi,segments.back().second);
        else segments.emplace_back(lo,hi);
    }
    raw.clear();
    for (auto [lo,hi]:segments) {
        for (auto [a,b]:cuts) {
            if (b<=lo || a>=hi) continue;
            if (lo<a) raw.emplace_back(lo,a);
            lo=std::max(lo,b);
        }
        if (lo<hi) raw.emplace_back(lo,hi);
    }
    return raw;
}
inline bool mp_clear(const RowGeometry& g,int cx,int cy) {
    for (int dx:{-57,57}) for (auto [lo,hi]:conducting_spans(g,84,cx+dx)) {
        const int gx=std::abs(dx)-24-20;
        const int gy=std::max(cy-20-hi,lo-cy-20);
        if ((gx<84 && gy<36) || gx*gx+std::max(0,gy)*std::max(0,gy)<36*36) return false;
    }
    return true;
}
inline bool terminal_geometry_ok(const RowGeometry& g,const std::vector<NetRoute>& routes) {
    for (const auto& n:routes) for (auto pt:n.terminals) {
        const int cx=x(pt.col),cy=y(pt.y/18);
        bool gate=pt.col%2;int margin=gate?40:16;
        auto spans=conducting_spans(g,gate?17:84,cx);
        int t=pt.y/18;
        int active=row_coordinate(t/12,local_track(t)<=4 ? 102:378);
        if (std::none_of(spans.begin(),spans.end(),[&](Span s){
            return s.first+margin<=cy && cy+margin<=s.second &&
                   (gate || (s.first<active && active<s.second));
        })) return false;
        if (gate && !mp_clear(g,cx,cy)) return false;
    }
    return true;
}
}
