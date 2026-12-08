#pragma once
#include "tech/tsmc7/cuts.hpp"


namespace stdgen::n7 {
// Occupied M0 sites from committed nets plus the proposed tree branch.
// Each failed variable retains the sites and owners that imposed its domain.
struct CutSite {
    int col,track,owner;
    bool via;
};
using CutRow=std::map<int,std::map<int,CutSite>>;
inline void add_site(CutRow& row,CutSite site) {
    auto [it,added]=row[site.track].emplace(site.col,site);
    if (!added) {
        if (it->second.owner!=site.owner) throw std::logic_error("shared M0 site");
        it->second.via|=site.via;
    }
}

struct CutVariable {
    CutSite left,right;
    bool hole;
    std::vector<int> choices; // absolute x, including physical VIA0 offsets
    std::vector<int> reason;
};

inline const CutSite* merge_blocker(const CutRow& row,int t,int center) {
    auto axis=row.find(t==2 ? 6:2);
    if (axis==row.end()) return nullptr;
    auto landing=axis->second.find((center-pitch)/(pitch/2));
    return landing==axis->second.end() ? nullptr:&landing->second;
}
inline bool cut_support(const CutRow& row,const CutVariable& a,int x1,const CutVariable& b,int x2) {
    if (!a.hole && !b.hole) {
        if (m0_mask(a.left.track)!=m0_mask(b.left.track)) return true;
        // An unfinished row can still acquire the matching half of a long B.
        // The final CutPlan must actually contain both halves.
        int dx=std::abs(x1-x2);
        if (x1==x2 || dx>=cm0_mask_pitch) return true;
        return cm0_pair_ok(dx,m0_mask(a.left.track)==256 &&
            !merge_blocker(row,a.left.track,x1) && !merge_blocker(row,b.left.track,x2));
    }
    if (a.hole && b.hole)
        return native_via_pair_ok(a.left.col,a.left.track,x1-x(a.left.col),
                                  b.left.col,b.left.track,x2-x(b.left.col),
                                  a.left.owner==b.left.owner ? NetRelation::Same:NetRelation::Different);
    return a.left.track!=b.left.track || native_cut_via_ok(x1,x2);
}

// Propagate domains shared between M0 gaps and biased vias. An empty domain
// proves the prefix impossible. A non-empty prefix still goes through the
// full native cut search before it can be written.
inline std::vector<CutSite> cut_conflict(const CutRow& row,int width) {
    std::vector<CutVariable> vars;
    for (const auto& [t,axis]:row) {
        for (auto it=axis.begin();it!=axis.end();++it) {
            auto site=it->second;
            if (site.via) vars.push_back({site,site,true,{x(site.col)-5,x(site.col),x(site.col)+5},{}});
            if (it==axis.begin()) continue;
            auto left=std::prev(it)->second;
            if (left.owner==site.owner) continue;
            CutVariable gap{left,site,false,{},{}};
            for (int c=x(left.col)+pitch/2;c<x(site.col);c+=pitch/2)
                if (native_cut_position(c,t,width)) gap.choices.push_back(c);
            left.via=site.via=false;
            if (gap.choices.empty()) return {left,site};
            vars.push_back(std::move(gap));
        }
    }
    std::vector<std::pair<int,int>> arcs;
    for (int i=0;i<int(vars.size());++i) {
        auto& a=vars[i]; a.reason={i};
        for (int j=0;j<i;++j) {
            auto& b=vars[j];
            if (a.choices.front()-b.choices.back()>=cm0_mask_pitch ||
                b.choices.front()-a.choices.back()>=cm0_mask_pitch) continue;
            if (a.hole!=b.hole && a.left.track!=b.left.track) continue;
            if (!a.hole && !b.hole && m0_mask(a.left.track)!=m0_mask(b.left.track)) continue;
            arcs.emplace_back(i,j);
            arcs.emplace_back(j,i);
        }
    }
    bool changed=true;
    while (changed) {
        changed=false;
        for (auto [i,j]:arcs) {
            auto& a=vars[i];const auto& b=vars[j];
            auto end=std::remove_if(a.choices.begin(),a.choices.end(),[&](int v){
                return std::none_of(b.choices.begin(),b.choices.end(),[&](int w){return cut_support(row,a,v,b,w);});
            });
            if (end==a.choices.end()) continue;
            changed=true; a.choices.erase(end,a.choices.end());
            for (int k:b.reason)
                if (std::find(a.reason.begin(),a.reason.end(),k)==a.reason.end()) a.reason.push_back(k);
            if (a.choices.empty()) {
                std::vector<CutSite> conflict;
                for (int k:a.reason) {
                    auto& v=vars[k];
                    auto left=v.left,right=v.right;
                    left.via=right.via=v.hole;
                    conflict.push_back(left);
                    if (!v.hole) {
                        conflict.push_back(right);
                        if (m0_mask(left.track)==256)
                            for (int c=x(left.col)+pitch/2;c<x(right.col);c+=pitch/2)
                                if (auto blocker=merge_blocker(row,left.track,c)) {
                                    auto site=*blocker;site.via=false;
                                    conflict.push_back(site);
                                }
                    }
                }
                return conflict;
            }
        }
    }
    // Arc consistency proves feasibility on a tree. Only cyclic components
    // with remaining choices need joint enumeration. Remove unconditional
    // edges first, so distant sections of a long row remain independent.
    std::vector<std::vector<int>> graph(vars.size());
    for (auto [i,j]:arcs) if (i<j) {
        bool restricts=false;
        for (int a:vars[i].choices) {
            for (int b:vars[j].choices)
                if (!cut_support(row,vars[i],a,vars[j],b)) {restricts=true;break;}
            if (restricts) break;
        }
        if (restricts) {graph[i].push_back(j);graph[j].push_back(i);}
    }
    std::vector<bool> seen(vars.size());
    std::vector<int> assignment(vars.size(),-1);
    for (int start=0;start<int(vars.size());++start) {
        if (seen[start] || graph[start].empty()) continue;
        std::vector<int> component{start};seen[start]=true;
        size_t degree=0;
        for (size_t k=0;k<component.size();++k) {
            int i=component[k];degree+=graph[i].size();
            for (int j:graph[i]) if (!seen[j]) {seen[j]=true;component.push_back(j);}
        }
        if (degree/2<component.size()) continue;
        std::stable_sort(component.begin(),component.end(),[&](int i,int j){
            return vars[i].choices.size()<vars[j].choices.size();
        });
        auto solve=[&](auto&& self,size_t k)->bool {
            if (k==component.size()) return true;
            int i=component[k];
            for (int value:vars[i].choices) {
                bool clear=std::all_of(graph[i].begin(),graph[i].end(),[&](int j){
                    return assignment[j]<0 || cut_support(row,vars[i],value,vars[j],assignment[j]);
                });
                if (!clear) continue;
                assignment[i]=value;
                if (self(self,k+1)) return true;
                assignment[i]=-1;
            }
            return false;
        };
        if (!solve(solve,0)) {
            std::vector<CutSite> out;
            for (int i:component) for (int k:vars[i].reason) {
                auto left=vars[k].left,right=vars[k].right;
                left.via=right.via=vars[k].hole;
                out.push_back(left);
                if (!vars[k].hole) out.push_back(right);
            }
            return out;
        }
    }
    return {};
}
}
