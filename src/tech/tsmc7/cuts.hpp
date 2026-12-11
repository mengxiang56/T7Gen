#pragma once
#include "tech/tsmc7/physical_tracks.hpp"
#include "tech/tsmc7/row_rules.hpp"
#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
#include <iterator>
#include <stdexcept>
#include <utility>
#include <vector>

namespace stdgen::n7 {
// The M0 grating becomes a set of wires only after cutting it between owners.
// Use the same cut plan to rank router candidates and to stream their polygons.
struct Cut { int track, center; };
struct CutPlan {
    std::vector<Cut> cuts;
    int violations = 0;
    std::map<std::pair<int,int>,int> via_offsets{};
    int via_shift(int column,int track) const {
        return via_offsets.at({column,track});
    }
};

// Coordinates are half nanometres, tracks are local to the device row.
inline bool native_cut_position(int center,int track,int width) {
    int edge=std::min(center,width-center);
    return edge>=cm0_mask_pitch || (m0_mask(track)==256 && edge==cm0_long_b_pitch);
}
inline bool native_cut_via_ok(int center,int via_x) { return std::abs(center-via_x)>=62; }
inline bool native_via_pair_ok(int col,int t,int shift,int col2,int t2,int shift2,NetRelation relation) {
    auto square=[](int cx,int t){return Rectangle{159,250,cx-20,y(t)-20,cx+20,y(t)+20};};
    auto pad=[](int c,int t){return Rectangle{31,m1_mask(c),x(c)-37,y(t)-140,x(c)+37,y(t)+140};};
    auto a=pad(col,t),b=pad(col2,t2);
    return !track_conflict(square(x(col)+shift,t),square(x(col2)+shift2,t2),relation,&a,&b);
}

struct CutSite { int col,track,owner; bool via; int via_owner=-1; };
using CutRow=std::map<int,std::map<int,CutSite>>;
inline void add_site(CutRow& row,CutSite site) {
    auto [it,added]=row[site.track].emplace(site.col,site);
    if (!added) {
        if (it->second.owner!=site.owner) throw std::logic_error("shared M0 site");
        it->second.via|=site.via;
    }
}

// A long cut is represented by its two physical track intersections. An
// undemanded second half is safe outside occupied wires. Within a bracket
// of like owners, preserve the existing island (including implicit spans).
inline bool cut_can_extend(const CutRow& row,int track,int center,std::vector<CutSite>* blockers=nullptr) {
    auto axis=row.find(track==2 ? 6 : 2);
    if (axis==row.end()) return true;
    int col=(center-pitch)/(pitch/2);
    auto it=axis->second.lower_bound(col);
    if (it!=axis->second.end() && it->first==col) {
        if (blockers) blockers->push_back(it->second);
        return false;
    }
    if (it==axis->second.begin() || it==axis->second.end() ||
        std::prev(it)->second.owner!=it->second.owner) return true;
    if (blockers) {
        blockers->push_back(std::prev(it)->second);
        blockers->push_back(it->second);
    }
    return false;
}

struct RowCutChoice {int center; bool extended=false;};
struct RowCutVariable {
    CutSite left,right;
    bool via;
    std::vector<RowCutChoice> choices;
};
inline bool cut_support(const RowCutVariable& a,RowCutChoice x1,const RowCutVariable& b,RowCutChoice x2) {
    int t=a.left.track,u=b.left.track;
    if (!a.via && !b.via) {
        if (m0_mask(t)!=m0_mask(u) || x1.center==x2.center) return true;
        return cm0_pair_ok(std::abs(x1.center-x2.center),x1.extended && x2.extended);
    }
    if (a.via && b.via) {
        int n=a.left.via_owner<0 ? a.left.owner : a.left.via_owner;
        int m=b.left.via_owner<0 ? b.left.owner : b.left.via_owner;
        return native_via_pair_ok(a.left.col,t,x1.center-x(a.left.col),b.left.col,u,
                                  x2.center-x(b.left.col),n==m ? NetRelation::Same : NetRelation::Different);
    }
    return (t!=u && (m0_mask(t)!=m0_mask(u) || !(a.via ? x2 : x1).extended)) ||
           native_cut_via_ok(x1.center,x2.center);
}

// Solve a partially occupied row with the same finite domains used for
// streaming. Each failed branch returns the operands of its contradiction.
inline bool realize_cut_row(const CutRow& row,int width,CutPlan* plan,std::vector<CutSite>* witness,
                            bool include_flanks=false,bool compulsory_only=false) {
    if (plan) *plan={};
    if (witness) witness->clear();
    std::vector<RowCutVariable> vars;
    std::vector<int> holes;
    for (const auto& [t,axis]:row) for (auto it=axis.begin();it!=axis.end();++it) {
        auto site=it->second;
        if (site.via) {
            holes.push_back(int(vars.size()));
            vars.push_back({site,site,true,{}});
            for (int d:via0_shifts) vars.back().choices.push_back({x(site.col)+d});
        }
        if (it==axis.begin()) continue;
        auto left=std::prev(it)->second;
        if (left.owner==site.owner) continue;
        int a=x(left.col),b=x(site.col);
        vars.push_back({left,site,false,{}});
        auto& choices=vars.back().choices;
        for (int c=a+pitch/2;c<b;c+=pitch/2) {
            if (!native_cut_position(c,t,width)) continue;
            if (std::min(c,width-c)>=cm0_mask_pitch) choices.push_back({c});
            // Future owners may split a like-owner bracket. During preflight
            // only a compulsory pad at the extension itself blocks it.
            auto other=row.find(t==2 ? 6 : 2);
            bool extend=compulsory_only ? other==row.end() || !other->second.count((c-pitch)/(pitch/2))
                                        : cut_can_extend(row,t,c);
            if (m0_mask(t)==256 && extend) choices.push_back({c,true});
        }
        std::stable_sort(choices.begin(),choices.end(),[&](auto l,auto r){
            return std::make_pair(l.extended,std::abs(2*l.center-a-b)) <
                   std::make_pair(r.extended,std::abs(2*r.center-a-b));
        });
    }
    std::vector<std::pair<int,int>> arcs;
    for (int i=0;i<int(vars.size());++i) for (int j=0;j<i;++j) {
        const auto& a=vars[i];const auto& b=vars[j];
        if ((!a.via || !b.via) && m0_mask(a.left.track)!=m0_mask(b.left.track)) continue;
        if (x(a.left.col)-x(b.right.col)>=cm0_mask_pitch || x(b.left.col)-x(a.right.col)>=cm0_mask_pitch) continue;
        arcs.emplace_back(i,j);
    }
    std::vector<int> selection(vars.size()),conflict;
    std::vector<bool> fixed(vars.size());
    // A default assignment often already works. Branch only on variables in
    // a violated constraint. A witness independent of this choice backjumps.
    auto solve=[&](auto&& self)->bool {
        conflict.clear();
        for (int i=0;i<int(vars.size());++i) if (vars[i].choices.empty()) {conflict={i};break;}
        for (auto [i,j]:arcs) {
            if (!conflict.empty()) break;
            if (!cut_support(vars[i],vars[i].choices[selection[i]],vars[j],vars[j].choices[selection[j]]))
                conflict={i,j};
        }
        if (conflict.empty() && holes.size()>=4) {
            std::vector<Via0Interval> points;
            for (int i:holes) {
                int center=vars[i].choices[selection[i]].center;
                int axis=x(vars[i].left.col);
                points.push_back({fixed[i] ? center : axis-5,fixed[i] ? center : axis+5,y(vars[i].left.track)});
            }
            auto group=via0_pattern_conflict(points);
            bool forced=!group.empty();
            if (!forced) {
                for (size_t k=0;k<holes.size();++k) {
                    int i=holes[k];
                    points[k].left=points[k].right=vars[i].choices[selection[i]].center;
                }
                group=via0_pattern_conflict(points);
            }
            for (int k:group) conflict.push_back(holes[k]);
            if (forced) return false;
        }
        if (conflict.empty()) return true;
        int pick=-1;
        for (int i:conflict) if (!fixed[i] && vars[i].choices.size()>1 &&
            (pick<0 || vars[i].choices.size()<vars[pick].choices.size())) pick=i;
        if (pick<0) return false;
        fixed[pick]=true;
        std::set<int> causes;
        for (size_t k=0;k<vars[pick].choices.size();++k) {
            selection[pick]=int(k);
            if (self(self)) return true;
            if (std::find(conflict.begin(),conflict.end(),pick)==conflict.end()) break;
            causes.insert(conflict.begin(),conflict.end());
            if (k+1==vars[pick].choices.size()) conflict.assign(causes.begin(),causes.end());
        }
        fixed[pick]=false;selection[pick]=0;
        return false;
    };
    if (!solve(solve)) {
        if (plan) plan->violations=1;
        if (witness) for (int i:conflict) {
            const auto& v=vars[i];
            auto left=v.left,right=v.right;
            left.via=right.via=v.via;
            witness->push_back(left);
            if (!v.via) {
                witness->push_back(right);
                if (m0_mask(left.track)==256) {
                    if (include_flanks) {
                        // Repair may move a flanking landing to change the
                        // neighboring interval, even when its present x is
                        // outside the failed gap. Keep the exact proof for
                        // final attribution and expose these handles to rip-up.
                        auto axis=row.find(left.track==2 ? 6 : 2);
                        if (axis!=row.end()) {
                            auto it=axis->second.lower_bound(left.col);
                            if (it!=axis->second.begin()) --it;
                            for (;it!=axis->second.end();++it) {
                                witness->push_back(it->second);
                                if (it->first>=right.col) break;
                            }
                        }
                    } else {
                        for (int center=x(left.col)+pitch/2;center<x(right.col);center+=pitch/2)
                            if (native_cut_position(center,left.track,width))
                                cut_can_extend(row,left.track,center,witness);
                    }
                }
            }
        }
        return false;
    }
    if (plan) {
        std::set<std::pair<int,int>> cuts;
        for (size_t i=0;i<vars.size();++i) {
            auto pt=vars[i].left;
            auto choice=vars[i].choices[selection[i]];
            if (vars[i].via) plan->via_offsets[{pt.col,pt.track}]=choice.center-x(pt.col);
            else {
                cuts.emplace(pt.track,choice.center);
                if (choice.extended) cuts.emplace(pt.track==2 ? 6 : 2,choice.center);
            }
        }
        for (auto [t,c]:cuts) plan->cuts.push_back({t,c});
    }
    return true;
}

inline CutPlan native_cuts(const std::vector<const NetRoute*>& routes,int width,
                           std::vector<CutSite>* witness=nullptr,const H240PinLanding* pin=nullptr) {
    CutRow row;
    CutPlan plan;
    std::map<std::string,int> nets;
    for (int i=0;i<int(routes.size());++i) {
        const auto* net=routes[i];
        int owner=nets.emplace(net->name,int(nets.size())).first->second;
        auto occupy=[&](int c,int t,bool via) {
            CutSite site{c,t,i,via,owner};
            auto previous=row[t].find(c);
            if (previous!=row[t].end() && previous->second.owner!=i) {
                if (witness) *witness={previous->second,site};
                plan.violations=1;
                return false;
            }
            add_site(row,site);
            return true;
        };
        for (auto [a,b]:net->edges) {
            for (auto p:{a,b}) if ((p.z==1 || p.z==2) && !occupy(p.col,p.y/18,p.z==2)) return plan;
            if (a.z==1 && b.z==1 && a.y==b.y)
                for (int c=std::min(a.col,b.col)+1;c<std::max(a.col,b.col);++c)
                    if (!occupy(c,a.y/18,false)) return plan;
        }
    }
    if (pin && !pin->net.empty()) {
        auto& axis=row[pin->track];
        auto anchor=axis.find(pin->anchor_col);
        if (anchor==axis.end() || routes.at(anchor->second.owner)->name!=pin->net)
            throw std::logic_error("missing M0 anchor for additional pin landing");
        auto site=anchor->second;
        for (int c=std::min(pin->column,pin->anchor_col);c<=std::max(pin->column,pin->anchor_col);++c) {
            auto occupied=axis.find(c);
            if (occupied!=axis.end() && occupied->second.owner!=site.owner) {
                if (witness) *witness={occupied->second,{c,pin->track,site.owner,c==pin->column,site.via_owner}};
                plan.violations=1;return plan;
            }
            add_site(row,{c,pin->track,site.owner,c==pin->column,site.via_owner});
        }
    }
    plan.violations=!realize_cut_row(row,width,&plan,witness);
    return plan;
}
// Single-row search also counts repeated gate contacts in its score.
inline CutPlan plan_cuts(const std::vector<const NetRoute*>& routes,int width) {
    auto plan=native_cuts(routes,width);
    for (const auto* route:routes) {
        std::map<int,int> gates;
        for (const auto& pt:route->terminals) if (pt.col%2 && ++gates[pt.col]==2) ++plan.violations;
    }
    return plan;
}

}
