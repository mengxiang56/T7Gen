#pragma once
#include "tech/tsmc7/grid.hpp"
#include <array>
#include <map>
#include <set>
#include <tuple>

namespace stdgen::n7 {
// Enumerate matching PMOS/NMOS diffusion trails at a given site budget.
// At a break, both rows reserve two PODE sites. At shared diffusion, both
// oriented terminal nets must agree with the preceding right diffusion.
inline std::vector<Placement> paired_trails(const Cell& cell,int sites) {
    std::array<std::vector<const Fet*>,2> rows;
    for (const auto& f:cell.devices) rows[f.pmos].push_back(&f);
    const int count=rows[0].size();
    if (count==0 || rows[1].size()!=rows[0].size() || count>12) return {};
    int extra=sites-count-2;
    if (extra<0 || extra%2 || extra>4) return {};
    const int breaks=extra/2;
    Placement order{{},{},0};
    // Keep different seam positions, even when their net-length estimates tie.
    using Cost=std::tuple<int,int,int>;
    using Bucket=std::multimap<Cost,Placement>;
    std::map<std::vector<int>,Bucket> buckets;
    std::vector<int> seams;
    size_t nodes=0;
    auto dfs=[&](auto&& self,int used_n,int used_p,int depth,int splits)->void {
        if (++nodes>500000) return;
        if (depth==count) {
            if (static_cast<int>(seams.size())!=breaks) return;
            std::map<std::string,std::pair<int,int>> spans;
            int bridges=0;
            for (int i:seams) {
                auto ends=[&](const Placed& l,const Placed& r) {
                    return std::array<std::string,2>{l.flipped ? l.fet.drain : l.fet.source,
                                                      r.flipped ? r.fet.source : r.fet.drain};
                };
                for (const auto& n:ends(order.n[i-1],order.n[i]))
                    for (const auto& p:ends(order.p[i-1],order.p[i]))
                        bridges+=(n==p && n!="VDD" && n!="VSS");
            }
            for (const auto* row:{&order.n,&order.p}) for (const auto& d:*row) {
                for (auto [net,x]:{std::make_pair(&d.fet.gate,d.x+1),
                     {&d.fet.source,d.x+(d.flipped?0:2)},{&d.fet.drain,d.x+(d.flipped?2:0)}}) {
                    if (*net=="VDD" || *net=="VSS") continue;
                    auto& range=spans.try_emplace(*net,x,x).first->second;
                    range.first=std::min(range.first,x);range.second=std::max(range.second,x);
                }
            }
            int length=0;
            for (auto& [net,range]:spans) length+=range.second-range.first;
            auto& bucket=buckets[seams];
            Cost key{splits,-bridges,length};
            if (bucket.size()<96 || key<bucket.rbegin()->first) {
                order.width=order.n.back().x+2;
                bucket.emplace(key,order);
                if (bucket.size()>96) bucket.erase(std::prev(bucket.end()));
            }
            return;
        }
        auto left=[](const Fet& d,bool flipped)->const std::string& {return flipped ? d.source : d.drain;};
        for (int i=0;i<count;++i) if (!(used_n&(1<<i)))
        for (int j=0;j<count;++j) if (!(used_p&(1<<j))) {
            const auto& n=*rows[0][i]; const auto& p=*rows[1][j];
            int cuts=splits+(n.gate!=p.gate);
            if (breaks && cuts) continue;
            for (int nf=0;nf<=int(n.source!=n.drain);++nf)
            for (int pf=0;pf<=int(p.source!=p.drain);++pf) {
                bool shared=!depth || (left(order.n.back().fet,!order.n.back().flipped)==left(n,nf)
                                    && left(order.p.back().fet,!order.p.back().flipped)==left(p,pf));
                for (int seam=int(!shared);seam<=int(depth && static_cast<int>(seams.size())<breaks);++seam) {
                    if (breaks-int(seams.size())-seam>count-depth-1) continue;
                    int x=depth ? order.n.back().x+2+4*seam : 0;
                    if (seam) seams.push_back(depth);
                    order.n.push_back({n,x,bool(nf)});order.p.push_back({p,x,bool(pf)});
                    self(self,used_n|(1<<i),used_p|(1<<j),depth+1,cuts);
                    order.n.pop_back();order.p.pop_back();
                    if (seam) seams.pop_back();
                }
            }
        }
    };
    dfs(dfs,0,0,0,0);
    std::vector<Placement> result;
    for (auto& [seam,bucket]:buckets)
        for (auto& item:bucket) result.push_back(std::move(item.second));
    return result;
}
// A break consumes sites in its own device row. Offset breaks in the two
// rows so that usable gates in one row can face PODE in the other.
inline std::vector<Placement> staggered_trails(const Cell& cell,int sites) {
    using Row=std::vector<Placed>;
    using Rows=std::map<int,std::vector<Row>>;
    std::array<Rows,2> orders;
    int gates=0;
    for (int top=0;top<2;++top) {
        std::vector<const Fet*> devices;
        for (const auto& f:cell.devices) if (f.pmos==bool(top)) devices.push_back(&f);
        int n=devices.size();
        if (!n || n>9 || sites!=n+4) return {};
        gates=n;
        Row row;
        auto walk=[&](auto&& self,int mask,int seam)->void {
            int i=row.size();
            if (i==n) {
                if (seam) orders[top][seam].push_back(row);
                return;
            }
            for (int j=0;j<n;++j) if (!(mask&(1<<j))) {
                auto& f=*devices[j];
                for (int flip=0;flip<=int(f.source!=f.drain);++flip) {
                    const auto& left=flip ? f.source : f.drain;
                    bool match=!i || left==(row.back().flipped ? row.back().fet.drain : row.back().fet.source);
                    for (int cut=int(!match);cut<=int(i && !seam);++cut) {
                        int split=cut ? i : seam;
                        if (split && orders[top][split].size()>=512) continue;
                        row.push_back({f,2*i+(split ? 4 : 0),bool(flip)});
                        self(self,mask|(1<<j),split);
                        row.pop_back();
                    }
                }
            }
        };
        walk(walk,0,0);
    }
    std::vector<Placement> result;
    for (const auto& [a,nrows]:orders[0]) for (const auto& [b,prows]:orders[1]) {
        if (a==b) continue;
        std::multimap<std::pair<int,int>,Placement> best;
        for (const auto& nr:nrows) for (const auto& pr:prows) {
            int cuts=0,span=0;
            for (int i=0;i<gates;++i) {
                int x=nr[i].x/2;
                int j=x-(x>=b+2 ? 2 : 0);
                if ((x<b || x>=b+2) && nr[i].fet.gate!=pr[j].fet.gate) ++cuts;
                int dist=2*gates;
                for (auto& p:pr) if (p.fet.gate==nr[i].fet.gate)
                    dist=std::min(dist,std::abs(nr[i].x-p.x));
                span+=dist;
            }
            auto score=std::make_pair(cuts,span);
            if (cuts>1 || (best.size()>=12 && score>=best.rbegin()->first)) continue;
            best.emplace(score,Placement{nr,pr,2*gates+4});
            if (best.size()>12) best.erase(std::prev(best.end()));
        }
        for (auto& it:best) result.push_back(std::move(it.second));
    }
    return result;
}
}
