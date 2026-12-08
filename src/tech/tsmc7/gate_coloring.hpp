#pragma once
#include "tech/tsmc7/grid.hpp"
#include <array>
#include <map>
#include <set>
#include <tuple>
#include <vector>

namespace stdgen::n7 {
// H240 120a geometry, in half nm. A matched pair of rail landings shares
// a single BVG across a row boundary; an unmatched landing stays a square.
struct GateVia {
    int cx,cy,hx,hy;
};
inline bool vg_edge(GateVia a,GateVia b) {
    int dx=std::abs(a.cx-b.cx)-a.hx-b.hx;
    int dy=std::abs(a.cy-b.cy)-a.hy-b.hy;
    bool bar=a.hy==54 || b.hy==54;
    bool both_small=a.hx==16 && b.hx==16;
    bool has_small=a.hx==16 || b.hx==16;
    // Derived G0 edges vary with the two contact classes and the direction
    // of the gap. A 54 nm bar is vertical in this row architecture.
    int projection=bar ? 60 : both_small ? 48 : 40;
    int side=bar && has_small ? 192 : both_small ? 184 : 188;
    int end=bar ? 206 : both_small ? 184 : 188;
    if ((dy<projection && dx<side) || (dx<projection && dy<end)) return true;
    int corner=has_small ? 182 : 192;
    if (bar) corner=a.hy==54 && b.hy==54 ? 188 : has_small ? 186 : 218;
    return dx>=projection && dy>=projection && dx<corner && dy<corner
        && dx*dx+dy*dy<corner*corner;
}

// Rebuild the conflict graph for each physical scenario: colors can change
// between scenarios, but one connected component cannot contain an odd cycle.
inline bool vg_bipartite(const std::vector<GateVia>& holes) {
    // Beyond the maximum corner threshold (218 half-nm), two holes
    // cannot conflict horizontally. Test just the local neighbors and
    // record opposite-color constraints in a parity union-find.
    struct Node {int parent,rank=0,parity=0;};
    std::vector<GateVia> sorted=holes;
    std::sort(sorted.begin(),sorted.end(),[](auto a,auto b){return a.cx<b.cx;});
    std::vector<Node> nodes;
    int max_half=0;
    for (auto hole:sorted) {
        nodes.push_back({static_cast<int>(nodes.size())});
        max_half=std::max(max_half,hole.hx);
    }
    auto root=[&](auto&& self,int i)->int {
        auto& node=nodes[i];
        if (node.parent!=i) {
            int parent=node.parent;
            node.parent=self(self,parent);
            node.parity^=nodes[parent].parity;
        }
        return node.parent;
    };
    for (int i=0;i<static_cast<int>(sorted.size());++i) {
        for (int j=i+1;j<static_cast<int>(sorted.size());++j) {
            if (sorted[j].cx-sorted[i].cx>=218+sorted[i].hx+max_half) break;
            if (!vg_edge(sorted[i],sorted[j])) continue;
            int a=root(root,i),b=root(root,j);
            int relation=1^nodes[i].parity^nodes[j].parity;
            if (a==b) {
                if (relation) return false;
            } else {
                if (nodes[a].rank<nodes[b].rank) std::swap(a,b);
                nodes[b].parent=a;
                nodes[b].parity=relation;
                if (nodes[a].rank==nodes[b].rank) ++nodes[a].rank;
            }
        }
    }
    return true;
}
inline std::set<int> rail_columns(const std::vector<Placed>& row,bool high) {
    const char* rail=high ? "VDD" : "VSS";
    std::set<int> cols;
    for (const auto& d:row) {
        if ((d.flipped ? d.fet.source : d.fet.drain)==rail) cols.insert(d.x);
        if ((d.flipped ? d.fet.drain : d.fet.source)==rail) cols.insert(d.x+2);
    }
    for (int gate:RailGateRuns(row).straps) cols.erase(gate+1);
    return cols;
}

using GateSites=std::vector<std::pair<int,int>>; // (column, track)
struct GateContext {
    int w;
    std::vector<GateVia> rails;
    bool library_neighbors;
    explicit GateContext(const Placement& p,bool library=false):w(width(p)),library_neighbors(library) {
        for (int top:{0,1}) for (int c:rail_columns(top ? p.p : p.n,top))
            rails.push_back({x(c),top ? height-34 : 34,20,20});
    }
    bool valid(const GateSites& sites,bool neighbors=true) const {
        std::vector<GateVia> base=rails;
        for (auto [col,t]:sites) base.push_back({x(col),y(t),16,16});
        if (!vg_bipartite(base)) return false;
        if (!neighbors) return true;
        auto join=[&](int seam,const std::vector<GateVia>& other) {
            auto holes=base;
            for (auto b:other) {
                bool merged=false;
                if (b.hx==20 && std::abs(b.cy-seam)==34) {
                    for (auto& a:holes) if (a.hx==20 && a.cx==b.cx && a.cy+b.cy==2*seam && a.cy!=b.cy) {
                        a.cy=seam;a.hy=54;merged=true;break;
                    }
                }
                if (!merged) holes.push_back(b);
            }
            return vg_bipartite(holes);
        };
        // The nearest rail is one site (57 nm) from either side wall.
        // Adjacent horizontal rail squares or merged bars have a 94 nm
        // edge gap, legal at equality. All signal squares are smaller.
        // Only the two vertical seams can add a conflict edge.
        for (int seam:{0,height}) {
            for (bool flip:{false,true}) {
                std::vector<GateVia> other;
                for (auto b:base) other.push_back({flip ? w-b.cx : b.cx,2*seam-b.cy,b.hx,b.hy});
                if (!join(seam,other)) return false;
            }
            // The normal H240 tap exposes two consecutive 20 nm landings on
            // each rail. Test every site phase including partial overlap.
            int outer=seam==0 ? -34 : height+34;
            for (int cx=-pitch;cx<=w;cx+=pitch)
                if (!join(seam,{{cx,outer,20,20},{cx+pitch,outer,20,20}})) return false;
            if (library_neighbors) {
                // A logic neighbor can leave holes in the row of rail taps.
                // At matched sites a pair becomes one long boundary via.
                // Enumerate each occupied subset spanning up to four sites.
                for (int pattern:{1,5,7,9,11,13,15}) {
                    for (int cx=-3*pitch;cx<=w;cx+=pitch) {
                        std::vector<GateVia> row;
                        for (int site=0;site<4;++site)
                            if (pattern & (1<<site)) row.push_back({cx+site*pitch,outer,20,20});
                        if (!join(seam,row)) return false;
                    }
                }
            }
        }
        return true;
    }
};
// VC.R.9.1 permits either 16 nm square via family at a square MP/M0
// landing. Assign silicon via types; each family must then admit its own
// two-mask coloring. The fixed signal MD vias remain in the VD graph.
struct GateAssignment { bool valid=false; std::vector<int> vd; };
inline GateAssignment assign_gates(const GateContext& context,const GateSites& gates,
                                   std::vector<GateVia> diffusion,bool long_bus_search=false) {
    GateAssignment result;
    if (!vg_bipartite(diffusion)) return result;
    if (context.valid(gates)) {result.valid=true;return result;}
    GateSites vg;
    std::vector<int> vd;
    // Gates remote from all fixed diffusion vias can use VD without adding
    // edges to those vias. Try that assignment on long buses first.
    if (long_bus_search && gates.size()>12) {
        auto family=diffusion;
        for (auto [col,t]:gates) {
            GateVia hole{x(col),y(t),16,16};
            if (std::none_of(diffusion.begin(),diffusion.end(),[&](auto fixed){return vg_edge(hole,fixed);})) {
                vd.push_back(col);
                family.push_back(hole);
            } else vg.emplace_back(col,t);
        }
        if (vg_bipartite(family) && context.valid(vg)) return {true,vd};
        vd.clear();vg.clear();
    }
    // Repeated fingers often alternate via families on adjacent gate sites.
    // Check both phases on the complete geometry before any prefix search.
    if (long_bus_search && gates.size()>12) {
        for (int phase:{0,1}) {
            auto family=diffusion;
            for (auto [col,t]:gates) {
                if ((col/2)%2==phase) {
                    vd.push_back(col);
                    family.push_back({x(col),y(t),16,16});
                } else vg.emplace_back(col,t);
            }
            if (vg_bipartite(family) && context.valid(vg)) return {true,vd};
            vd.clear();vg.clear();
        }
    }
    unsigned visited=0;
    auto choose=[&](auto&& self,size_t i)->bool {
        if (++visited>8192) return false;
        if (i==gates.size()) {
            if (!context.valid(vg)) return false;
            result={true,vd};
            return true;
        }
        auto [col,track]=gates[i];
        vg.push_back(gates[i]);
        if (context.valid(vg,long_bus_search && gates.size()>12) && self(self,i+1)) return true;
        vg.pop_back();
        vd.push_back(col);
        diffusion.push_back({x(col),y(track),16,16});
        if (vg_bipartite(diffusion) && self(self,i+1)) return true;
        diffusion.pop_back();vd.pop_back();
        return false;
    };
    choose(choose,0);
    return result;
}
// If fixed MD via families exhaust the narrow-width search, try changing
// one signal MD landing as well. The two mask families remain independent.
// A signal square on tracks 2..8 has >=104 nm edge clearance to the
// opposite row's signal squares, so only VG needs the neighboring rail graph.
inline bool try_md_family(const GateContext& context,const GateSites& gates,
                          const GateSites& md,Placement& placement) {
    for (auto moved:md) {
        std::vector<GateVia> diffusion;
        for (auto [col,t]:md) if (std::make_pair(col,t)!=moved)
            diffusion.push_back({x(col),y(t),16,16});
        // Keep the moved MD on VG and let the MP vias choose either family.
        auto with_md=context;
        with_md.rails.push_back({x(moved.first),y(moved.second),16,16});
        auto assignment=assign_gates(with_md,gates,std::move(diffusion));
        if (!assignment.valid) continue;
        placement.gate_vd_columns=std::move(assignment.vd);
        placement.diffusion_vg_site=moved;
        return true;
    }
    return false;
}
inline GateSites routed_gates(const std::vector<NetRoute>& routes) {
    GateSites sites;
    for (const auto& net:routes) for (const auto& pt:net.terminals)
        if (pt.col%2) sites.emplace_back(pt.col,pt.y/18);
    std::sort(sites.begin(),sites.end());
    return sites;
}
}
