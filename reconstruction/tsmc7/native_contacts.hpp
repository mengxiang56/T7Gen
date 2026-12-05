#pragma once
#include "od_budget.hpp"
#include "physical_tracks.hpp"

namespace stdgen::n7 {
inline int row_coordinate(int r,int v) {return r*height+(r%2 ? height-v:v);}

struct GateCuts {
    std::vector<std::vector<int>> seams;
    std::vector<std::map<int,int>> stops; // row -> PO axis -> absolute cutoff centre
    const auto& operator[](int edge) const {return seams.at(edge);}
};

inline GateCuts gate_windows(const Placement& p,int rows) {
    GateCuts plan;
    plan.seams.resize(rows+1);
    plan.stops.resize(rows);
    std::vector<std::set<int>> double_pode(rows);
    std::vector<Placement> bands;
    for (int r=0;r<rows;++r) {
        auto row=row_view(p,r);
        if (!p.extend_pode) {bands.push_back(std::move(row));continue;}
        RowGeometry local;
        draw(local,row,{});
        // Only device-island ends may receive a signal gate extension.
        // Opening the PODE of subsequently inserted FILL3-style dummy OD
        // can make Calibre extract its centre PO as an extra transistor.
        std::map<int,int> marked;
        for (auto b:local.boxes) if (b.layer==206 && b.mask==28)
            marked[(b.left+b.right)/2]|=b.bottom==64 ? 1:2;
        for (auto [axis,both]:marked) if (both==3) double_pode[r].insert(axis);
        bands.push_back(std::move(row));
    }
    for (int edge=1;edge<rows;++edge) {
        std::map<int,std::string> ends[2];
        std::set<int> axes;
        for (int side:{0,1}) {
            const auto& row=bands[edge-1+side];
            const auto& near=edge%2 ? row.p:row.n;
            const auto& far=edge%2 ? row.n:row.p;
            for (auto band:{&far,&near}) for (const auto& d:*band) {
                int axis=x(d.x+1);
                ends[side][axis]=d.fet.gate;
                axes.insert(axis);
            }
        }
        for (int axis:axes) {
            auto lo=ends[0].find(axis),hi=ends[1].find(axis);
            if (lo!=ends[0].end() && hi!=ends[1].end()) {
                if (lo->second==hi->second) plan.seams[edge].push_back(axis);
                continue;
            }
            int vacant=lo==ends[0].end() ? edge-1:edge;
            if (!double_pode[vacant].count(axis) || plan.stops[vacant].count(axis)) continue;
            // One owner per dummy column; stop past the receiving inner M0
            // track, leaving 10 nm from the edge of its 20 nm MP square.
            plan.stops[vacant][axis]=edge*height+(vacant==edge ? 256:-256);
            plan.seams[edge].push_back(axis);
        }
    }
    return plan;
}

inline void append_device_row(RowGeometry& out,const RowGeometry& local,int r,
                              const GateCuts& windows,
                              const std::vector<std::array<int,4>>& fixed={}) {
    if (fixed.empty()) for (auto [axis,cy]:windows.stops.at(r))
        out.box(17,11,axis-57,cy-16,axis+57,cy+16);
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
// Recheck the printed, cut PO against every functional gate and selected MP.
inline bool gate_domains_ok(const RowGeometry& g,const Placement& p,const std::vector<NetRoute>& routes) {
    std::map<std::pair<int,Span>,std::string> owners;
    for (auto band:{&p.n,&p.p}) for (const auto& d:*band) {
        int axis=x(d.x+1),cy=row_coordinate(d.row,d.fet.pmos?378:102);
        auto spans=conducting_spans(g,17,axis);
        auto it=std::find_if(spans.begin(),spans.end(),[&](Span s){return s.first<=cy-38 && cy+38<=s.second;});
        if (it==spans.end()) return false;
        auto [prior,inserted]=owners.emplace(std::make_pair(axis,*it),d.fet.gate);
        if (!inserted && prior->second!=d.fet.gate) return false;
    }
    for (const auto& net:routes) for (auto pt:net.terminals) if (pt.col%2) {
        int axis=x(pt.col),cy=y(pt.y/18);
        auto spans=conducting_spans(g,17,axis);
        auto it=std::find_if(spans.begin(),spans.end(),[&](Span s){return s.first+40<=cy && cy+40<=s.second;});
        if (it==spans.end()) return false;
        auto owner=owners.find({axis,*it});
        if (owner==owners.end() || owner->second!=net.name.substr(0,net.name.find('@'))) return false;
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
