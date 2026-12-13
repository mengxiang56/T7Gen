#pragma once
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/physical_tracks.hpp"

namespace stdgen::n7 {
inline int row_coordinate(int r,int v) {return r*height+(r%2 ? height-v:v);}

struct GateCuts {
    std::vector<std::map<int,std::string>> md; // internal edge -> column and signal owner
    std::vector<std::vector<int>> seams;
    std::vector<std::map<int,int>> stops; // row -> PO axis -> absolute cutoff centre
    const auto& operator[](int edge) const {return seams.at(edge);}
};

inline GateCuts functional_windows(const Placement& p,int rows) {
    GateCuts plan;
    plan.seams.resize(rows+1);
    plan.stops.resize(rows);
    plan.md.resize(rows+1);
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
        for (auto [axis,both]:marked) if (both==3 &&
            std::none_of(local.boxes.begin(),local.boxes.end(),[&](const Rectangle& b) {
                return b.layer==84 && b.mask==2 && b.left<axis+8 && axis-8<b.right;
            })) double_pode[r].insert(axis);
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
        const auto lower=stripe(edge%2 ? bands[edge-1].p:bands[edge-1].n);
        const auto upper=stripe(edge%2 ? bands[edge].p:bands[edge].n);
        for (const auto& [col,net]:lower) {
            auto other=upper.find(col);
            if (!(col%2) && !rail(net) && net!="VBB" && net!="VPP" &&
                other!=upper.end() && other->second==net) plan.md[edge].emplace(col,net);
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
        } else if (b.layer==84 && b.mask==20 && (b.bottom<0 || b.top>height)) {
            // Rail CMD uses one half-CPP on each side of an MD axis.
            // Remove the aperture from both mirrored row contributions.
            const int edge=(b.bottom<0 ? row_coordinate(r,0):row_coordinate(r,height))/height;
            int left=b.left;
            for (const auto& bridge:windows.md.at(edge)) {
                const int axis=x(bridge.first);
                if (axis<left || axis>=b.right) continue;
                if (left<axis-pitch/2) out.box(84,20,left,low,axis-pitch/2,high);
                left=axis+pitch/2;
            }
            if (left<b.right) out.box(84,20,left,low,b.right,high);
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
// Check the effective MD after both rows, rail taps and local CMD were printed.
inline bool md_bridges_ok(const RowGeometry& g,const Placement& p,const GateCuts& windows) {
    for (size_t edge=1;edge+1<windows.md.size();++edge) {
        const int seam=int(edge)*height;
        for (const auto& [col,net]:windows.md[edge]) {
            const int axis=x(col);
            const auto spans=conducting_spans(g,84,axis);
            const auto bridge=std::find_if(spans.begin(),spans.end(),[&](Span s){
                return s.first<seam-102 && s.second>seam+102;
            });
            if (bridge==spans.end()) return false;
            for (auto b:g.boxes) if (b.layer==179 && b.left<axis+24 && b.right>axis-24 &&
                b.bottom<seam+60 && b.top>seam-60) return false;
            for (auto band:{&p.n,&p.p}) for (const auto& d:*band) {
                int cy=row_coordinate(d.row,d.fet.pmos ? 378:102);
                if (cy<=bridge->first || cy>=bridge->second) continue;
                if ((d.x==col && (d.flipped ? d.fet.source:d.fet.drain)!=net) ||
                    (d.x+2==col && (d.flipped ? d.fet.drain:d.fet.source)!=net)) return false;
            }
        }
    }
    return true;
}
// A CPO run ends at the last PO stripe that it crosses. On a row boundary
// a train of standard fillers can extend the opposite end indefinitely.
// Mirroring a leaf exchanges left and right but preserves electrical domains.
struct CpoEndpoint {
    int axis, cut_y;
    Span below, above;
    std::array<std::vector<Rectangle>,2> mp;
    int extension_edge=-1; // boundary feeding this endpoint, if present
    bool different_owners=false;
    int side(int cy) const {
        if (below.first<cy && cy<below.second) return 0;
        if (above.first<cy && cy<above.second) return 1;
        return -1;
    }
    bool violated() const {return !mp[0].empty() && !mp[1].empty();}
};

inline std::vector<CpoEndpoint> cpo_endpoints(const RowGeometry& g,const Placement& p) {
    constexpr int long_cut=6000; // 3 um, in half nm
    const int w=width(p);
    std::map<Span,std::vector<Span>> bands;
    for (const auto& b:g.boxes) if (b.layer==17) {
        if (b.mask==11) bands[{b.bottom,b.top}].emplace_back(b.left,b.right);
    }
    std::vector<CpoEndpoint> result;
    for (auto& [band,raw]:bands) {
        std::sort(raw.begin(),raw.end());
        std::vector<Span> runs;
        for (auto [lo,hi]:raw) {
            if (runs.empty() || lo>runs.back().second) runs.emplace_back(lo,hi);
            else runs.back().second=std::max(runs.back().second,hi);
        }
        int mid=(band.first+band.second)/2;
        for (auto [lo,hi]:runs) {
            bool left=lo<=0,right=hi>=w;
            int length=hi-lo;
            // At the internal row phase, the longest non-through library
            // extension is two sites. A mirrored copy can also meet itself.
            // Full-width same-phase strips can repeat at every site boundary.
            int extension=std::max(length,2*pitch);
            bool repeat=(band.first<=((mid+height/2)/height)*height &&
                         ((mid+height/2)/height)*height<=band.second) || (left && right);
            if (length<long_cut && (!(left || right) || (!repeat && length+extension<long_cut))) continue;
            for (bool last:{false,true}) {
                if (length<long_cut && !(last?left:right)) continue;
                int axis=0;
                bool found=false;
                for (const auto& po:g.boxes) {
                    if (po.layer!=17 || po.mask!=0 || po.right<=lo || po.left>=hi ||
                        po.bottom>=band.second || po.top<=band.first) continue;
                    int a=(po.left+po.right)/2;
                    if (!found || (last ? a>axis : a<axis)) {axis=a;found=true;}
                }
                if (!found) continue;
                CpoEndpoint e{axis,mid,{},{},{}};
                for (auto s:conducting_spans(g,17,axis)) {
                    if (s.second==band.first) e.below=s;
                    if (s.first==band.second) e.above=s;
                }
                if (e.below==Span{} || e.above==Span{}) continue;
                std::array<std::set<std::string>,2> owners;
                for (auto bandp:{&p.p,&p.n}) for (auto& d:*bandp) if (x(d.x+1)==axis) {
                    int side=e.side(row_coordinate(d.row,d.fet.pmos?378:102));
                    if (side>=0) owners[side].insert(d.fet.gate);
                }
                if (owners[0].size()==1 && owners[0]==owners[1]) continue;
                if (last && left) e.extension_edge=0;
                if (!last && right) e.extension_edge=w;
                e.different_owners=!owners[0].empty() && !owners[1].empty();
                // Include printed straps as well as selected square MPs.
                for (const auto& b:g.boxes) if (b.layer==84 && b.mask==2) {
                    for (int side:{0,1}) {
                        auto span=side?e.above:e.below;
                        if (b.top<=span.first || b.bottom>=span.second) continue;
                        for (const auto& po:g.boxes) if (po.layer==17 && po.mask==0 &&
                            (po.left+po.right)/2==axis && po.left<b.right && b.left<po.right &&
                            std::max({b.bottom,span.first,po.bottom})<std::min({b.top,span.second,po.top})) {
                            e.mp[side].push_back(b);break;
                        }
                    }
                }
                result.push_back(std::move(e));
            }
        }
    }
    return result;
}

// A boundary aperture joins only two floating dummy PO components. Require a
// printed PODE across every OD intersection, including subsequently filled OD.
inline bool boundary_pode(const RowGeometry& row,int axis) {
    bool marked=false;
    for (const auto& b:row.boxes) {
        if (b.right<=axis-8 || b.left>=axis+8) continue;
        if (b.layer==84 && b.mask==2) return false;
        if (b.layer!=6 || b.mask!=0) continue;
        if (std::none_of(row.boxes.begin(),row.boxes.end(),[&](const Rectangle& marker){
            return marker.layer==206 && marker.mask==28 && marker.left<=axis-8 &&
                   marker.right>=axis+8 && marker.bottom<=b.bottom && marker.top>=b.top;
        })) return false;
        marked=true;
    }
    return marked;
}

inline GateCuts gate_windows(const Placement& p,int rows) {
    auto plan=functional_windows(p,rows);
    if (rows<2 || !p.fixed_cpo.empty()) return plan;
    RowGeometry printed;
    std::vector<RowGeometry> local(rows);
    for (int r=0;r<rows;++r) {
        auto row=row_view(p,r);
        draw(local[r],row,{});
        std::string failure;
        if (!budget_od(local[r],row,failure)) return plan;
        append_device_row(printed,local[r],r,plan);
    }
    for (const auto& end:cpo_endpoints(printed,p)) {
        int edge=end.cut_y/height;
        if (!end.different_owners || end.extension_edge<0 || edge<1 || edge>=rows ||
            end.cut_y!=edge*height) continue;
        int axis=end.extension_edge==0 ? pitch/2 : width(p)-pitch/2;
        if (!boundary_pode(local[edge-1],axis) || !boundary_pode(local[edge],axis)) continue;
        auto& windows=plan.seams[edge];
        auto at=std::lower_bound(windows.begin(),windows.end(),axis);
        if (at==windows.end() || *at!=axis) windows.insert(at,axis);
    }
    return plan;
}

// Recheck the selected local short on the transformed, cut geometry. Each
// continuous MD may touch only diffusion of the selected owner, also across
// a row seam. A contacted dummy PO cannot extend into a different gate.
inline bool local_signal_bridge_ok(const RowGeometry& g,const Placement& p,const Placement& row,int r) {
    if (row.md_bridge<0 || row.bridge_source_n<0 || row.bridge_source_p<0) return false;
    const int c=row.md_bridge;
    const auto lower=stripe(row.n),upper=stripe(row.p);
    auto n=lower.find(row.bridge_source_n),u=upper.find(row.bridge_source_p);
    if (n==lower.end() || u==upper.end() || n->second!=u->second || rail(n->second)) return false;
    const auto& owner=n->second;
    const int axis=x(c);
    const int y0=row_coordinate(r,84), y1=row_coordinate(r,396);
    const auto spans=conducting_spans(g,84,axis);
    auto md=std::find_if(spans.begin(),spans.end(),[&](Span s) {
        return s.first<std::min(y0,y1) && s.second>std::max(y0,y1);
    });
    if (md==spans.end()) return false;
    for (auto band:{&p.n,&p.p}) for (const auto& d:*band) {
        int cy=row_coordinate(d.row,d.fet.pmos?378:102);
        if (cy<=md->first || md->second<=cy) continue;
        if ((d.x==c && (d.flipped?d.fet.source:d.fet.drain)!=owner) ||
            (d.x+2==c && (d.flipped?d.fet.drain:d.fet.source)!=owner)) return false;
    }
    for (bool high:{false,true}) {
        const int from=high?row.bridge_source_p:row.bridge_source_n;
        if (from==c) continue;
        const int gate=x((from+c)/2),cy=high?y1:y0;
        int l=std::min(axis,x(from)),h=std::max(axis,x(from));
        bool printed=false;
        for (const auto& b:g.boxes) if (b.layer==84 && b.mask==2) {
            if (b.left==l && b.right==h && b.bottom==cy-22 && b.top==cy+22) {
                printed=true;
                continue;
            }
            int dx=std::max({0,l-b.right,b.left-h});
            int dy=std::max({0,cy-22-b.top,b.bottom-cy-22});
            if (dx*double(dx)+dy*double(dy)<82*82) return false;
        }
        if (!printed) return false;
        for (int axis:{x(from),x(c)}) {
            const auto md_spans=conducting_spans(g,84,axis);
            if (std::none_of(md_spans.begin(),md_spans.end(),[&](Span s) {
                return s.first<=cy-22 && cy+22<=s.second;
            })) return false;
        }
        const auto po=conducting_spans(g,17,gate);
        const auto conductor=std::find_if(po.begin(),po.end(),[&](Span s) {
            return s.first+46<=cy-22 && cy+22<=s.second-46;
        });
        if (conductor==po.end()) return false;
        for (auto band:{&p.n,&p.p}) for (const auto& d:*band) {
            int gate_y=row_coordinate(d.row,d.fet.pmos?378:102);
            if (x(d.x+1)==gate && conductor->first<gate_y && gate_y<conductor->second && d.fet.gate!=owner)
                return false;
        }
    }
    return true;
}
inline bool signal_bridges_ok(const RowGeometry& g,const Placement& p,int rows) {
    if (p.signal_bridge_row<0)
        return rows!=1 || p.bridge_source_n<0 || local_signal_bridge_ok(g,p,p,0);
    if (p.signal_bridge_row>=rows) return false;
    return local_signal_bridge_ok(g,p,row_view(p,p.signal_bridge_row),p.signal_bridge_row);
}
inline bool mp_clear(const RowGeometry& g,int cx,int cy) {
    for (int dx:{-57,57}) for (auto [lo,hi]:conducting_spans(g,84,cx+dx)) {
        const int gx=std::abs(dx)-24-20;
        const int gy=std::max(cy-20-hi,lo-cy-20);
        if ((gx<84 && gy<36) || gx*gx+std::max(0,gy)*std::max(0,gy)<36*36) return false;
    }
    return true;
}
// CCI can extract a floating FILL3 as a MOS when a contacted PO
// segment crosses either PODE end of its OD. A CPO between the MP
// and the island disconnects them, even on a common grating axis.
inline bool fill3_end_contact(const RowGeometry& g,const Rectangle& od) {
    for (int axis:{od.left+8,od.right-8}) {
        for (auto [bottom,top]:conducting_spans(g,17,axis)) {
            if (top<=od.bottom || bottom>=od.top) continue;
            for (const auto& mp:g.boxes)
                if (mp.layer==84 && mp.mask==2 && mp.left<axis+8 && axis-8<mp.right &&
                    mp.bottom<top && bottom<mp.top) return true;
        }
    }
    return false;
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
    // A FILL3 and a single functional transistor have the same OD outline.
    // For each non-device centre, follow the printed PO after seam CPO cuts:
    // even a contact or a functional gate in a different row would bias it.
    for (const auto& od:g.boxes) {
        if (od.layer!=6 || od.mask!=0 || od.right-od.left!=2*pitch+16) continue;
        const int axis=(od.left+od.right)/2;
        const int cy=(od.bottom+od.top)/2;
        bool functional=false;
        for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band)
            if (x(d.x+1)==axis && row_coordinate(d.row,d.fet.pmos?378:102)==cy)
                functional=true;
        if (functional) continue;
        if (fill3_end_contact(g,od)) return false;
        const auto spans=conducting_spans(g,17,axis);
        const auto po=std::find_if(spans.begin(),spans.end(),[&](Span s) {
            return s.first<=od.bottom && od.top<=s.second;
        });
        if (po==spans.end() || owners.count({axis,*po})) return false;
        for (const auto& mp:g.boxes)
            if (mp.layer==84 && mp.mask==2 && mp.left<axis+8 && axis-8<mp.right &&
                mp.bottom<po->second && po->first<mp.top) return false;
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
