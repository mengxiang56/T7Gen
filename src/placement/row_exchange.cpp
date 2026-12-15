#include "placement/paired_windows.hpp"
#include "placement/row_compaction.hpp"
#include "placement/layout_key.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include "search_log.hpp"
#include <algorithm>
#include <limits>
#include <set>

namespace stdgen::placement {
namespace {
using Clock = Config::Clock;
using namespace paired;
struct Cut {
    int row, first, last, retained, inside, damage;
    int length() const { return last-first; }
};
struct Replace {
    int cost;
    bool reverse;
};
constexpr int impossible = 1000000;
struct Change {
    const Cut *out, *in;
    bool reverse;
};
struct Cycle {
    int cost;
    std::vector<Change> changes;
};

// Whitespace costs two slots only when the two diffusion pairs differ.
// Count the exposed outer joints separately from the unchanged interior.
std::vector<Cut> intervals(const Row& row,int r) {
    int count = int(row.size());
    std::vector<int> span(count+1);
    for (int i=0;i<count;++i)
        span[i+1]=span[i]+1+2*(i && row[i-1].right!=row[i].left);
    auto width = [&](int start,int stop) {
        if (start==stop) return 0;
        return span[stop]-span[start+1]+1;
    };
    auto damage = [&](int i) {
        if (!i || i==count || row[i-1].right!=row[i].left) return 0;
        int cost=0;
        for (auto* d:row[i].device)
            cost+=n7::rail(d->flipped ? d->fet.source:d->fet.drain) ? 1:12;
        return cost;
    };
    std::vector<Cut> result;
    for (int i=0;i<=count;++i) {
        for (int j=i;j<=std::min(count,i+6);++j) {
            if (i==0 && j==count) continue;
            result.push_back({r,i,j,width(0,i)+width(j,count),width(i,j),damage(i)+(i==j ? 0:damage(j))});
        }
    }
    return result;
}

Replace substitute(const std::vector<Row>& rows,const Cut& out,const Cut& in,int slots) {
    const auto& dst=rows[out.row];
    const auto& src=rows[in.row];
    const auto* before=out.first ? &dst[out.first-1].right:nullptr;
    const auto* after=out.last<int(dst.size()) ? &dst[out.last].left:nullptr;
    int need=out.retained+in.inside;
    bool reverse=false;
    int travel=0;
    if (in.length()) {
        const auto& a=src[in.first].left;
        const auto& b=src[in.last-1].right;
        int direct=(before && *before!=a)+(after && b!=*after);
        int flipped=(before && *before!=b)+(after && a!=*after);
        need+=2*std::min(direct,flipped);
        reverse=flipped<direct;
        const int x=before ? dst[out.first-1].x()+1:0;
        travel=std::abs(x-src[in.first].x())+3*std::abs(out.row-in.row);
    } else if (before && after && *before!=*after) need+=2;
    if (need>slots) return {impossible,false};
    return {out.damage+travel+in.length()*3+need-out.retained-out.inside+int(reverse),reverse};
}

// Choose the placement nearest to the original landing positions. For
// each possible last slot, either continue a matching diffusion pair or
// use the best earlier prefix that leaves at least two empty gate slots.
bool place_row(const Row& row,int r,int slots,Placement& p) {
    std::vector<int> prev(slots),next(slots);
    std::vector<std::vector<int>> trace(row.size(),std::vector<int>(slots,-1));
    for (size_t i=0;i<row.size();++i) {
        const bool shared=i && row[i-1].right==row[i].left;
        int best=-1;
        for (int x=0;x<slots;++x) {
            if (x>=3 && (best<0 || prev[x-3]<prev[best])) best=x-3;
            int cost=i ? impossible:0;
            int from=-1;
            if (best>=0 && i) {
                cost=prev[best]+2;
                from=best;
            }
            if (x && shared && prev[x-1]<=cost) {
                cost=prev[x-1];
                from=x-1;
            }
            int delta=std::abs(x-row[i].x());
            next[x]=cost+delta+(row[i].row()==r && delta ? 5:0);
            trace[i][x]=from;
        }
        prev.swap(next);
    }
    // Coincident last N/P sites leave no opposite-band obstruction.
    // Greedy FILL3 advances by exactly three CPP on the right edge.
    for (int x=0;x<slots;++x) {
        int last=2*(x+1);
        if (!n7::right_fill_reachable(last,last,2*slots)) prev[x]=impossible;
    }
    auto it=std::min_element(prev.begin(),prev.end());
    if (*it>=impossible) return false;
    int x=int(it-prev.begin());
    size_t start=p.n.size();
    for (int i=int(row.size())-1;i>=0;--i) {
        for (const auto* original:row[i].device) {
            auto& d=(original->fet.pmos ? p.p:p.n).emplace_back(*original);
            d.row=r;
            d.x=x*2;
            d.flipped^=row[i].reversed;
        }
        x=trace[i][x];
    }
    for (auto* band:{&p.n,&p.p}) std::reverse(band->begin()+start,band->end());
    return true;
}

Row replace(const std::vector<Row>& rows,const Change& c) {
    const auto& dst=rows[c.out->row];
    const auto& src=rows[c.in->row];
    Row row(dst.begin(),dst.begin()+c.out->first);
    row.insert(row.end(),src.begin()+c.in->first,src.begin()+c.in->last);
    if (c.reverse) {
        auto first=row.begin()+c.out->first;
        std::reverse(first,row.end());
        for (auto it=first;it!=row.end();++it) it->reverse();
    }
    row.insert(row.end(),dst.begin()+c.out->last,dst.end());
    return row;
}

using Options=std::multimap<int,Cycle>;
void retain(Options& pool,Cycle item,size_t limit) {
    if (pool.size()==limit && pool.rbegin()->first<=item.cost) return;
    pool.emplace(item.cost,std::move(item));
    if (pool.size()>limit) pool.erase(std::prev(pool.end()));
}
}

std::vector<paired::Row> paired::extract(const Placement& parent,int count,int width) {
    if (count<2 || count>8 || width<2 || width%2 || width>parent.width ||
        !parent.fixed_cpo.empty() || parent.n.size()!=parent.p.size() || width>256) return {};
    for (const auto* band:{&parent.n,&parent.p}) for (const auto& d:*band)
        if (d.row<0 || d.row>=count || d.x<0 || d.x%2 || d.x+2>parent.width) return {};
    std::vector<Row> rows(count);
    for (int r=0;r<count;++r) {
        std::map<int,std::array<const Placed*,2>> sites;
        for (const auto* band:{&parent.n,&parent.p}) for (const auto& d:*band) if (d.row==r) {
            auto& entry=sites[d.x][d.fet.pmos];
            if (entry) return {};
            entry=&d;
        }
        if (sites.empty()) return {};
        for (const auto& [x,pair]:sites) {
            if (!pair[0] || !pair[1]) return {};
            Site site{pair,{},{}};
            for (auto* d:pair) {
                site.left[d->fet.pmos]=d->flipped ? d->fet.source:d->fet.drain;
                site.right[d->fet.pmos]=d->flipped ? d->fet.drain:d->fet.source;
            }
            rows[r].push_back(site);
        }
    }
    return rows;
}

std::optional<Placement> paired::pack(const Placement& parent,const std::vector<Row>& proposal,int width) {
    const int count=int(proposal.size()),slots=width/2;
    Placement p{{},{},width};
    p.packed_rows=p.plan_contacts=p.extend_pode=true;
    p.reported_width=width+1;
    p.route_seeds=parent.route_seeds;
    bool valid=true;
    for (int r=0;r<count && valid;++r) {
        if (!place_row(proposal[r],r,slots,p)) {valid=false;break;}
        auto row=n7::row_view(p,r);
        n7::RowGeometry geometry;
        n7::draw(geometry,row,{});
        std::string reason;
        valid=n7::supply_gates_connected(row) && n7::budget_od(geometry,row,reason);
    }
    if (!valid) return {};
    return p;
}

std::vector<Placement> exchange_rows(const Placement& parent,int count,int width,
                                     size_t limit,Clock::time_point end) {
    if (!limit || width>=parent.width) return {};
    auto rows=paired::extract(parent,count,width);
    if (rows.empty()) return {};
    std::vector<std::vector<Cut>> cuts;
    const int slots=width/2;
    int critical=0;
    for (int r=0;r<count;++r) {
        cuts.push_back(intervals(rows[r],r));
        if (cuts.back().front().retained>slots) critical|=1<<r;
    }
    // Rank directed substitutions independently. A two- or three-row
    // cycle consumes each removed interval once. An empty interval is
    // an insertion point and implements a one-way transfer.
    std::map<int,Options> actions;
    struct Edge {const Cut* in;Replace fit;};
    using Neighbors=std::vector<std::vector<Edge>>;
    std::map<const Cut*,Neighbors> edges;
    for (int r=0;r<count;++r) for (const auto& a:cuts[r]) {
        if (Clock::now()>=end) return {};
        auto& destinations=edges[&a];
        destinations.resize(count);
        for (int s=0;s<count;++s) if (r!=s) {
            auto& choices=destinations[s];
            for (const auto& b:cuts[s]) {
                if (!a.length() && !b.length()) continue;
                auto ab=substitute(rows,a,b,slots);
                if (ab.cost==impossible) continue;
                choices.push_back({&b,ab});
                if (r>=s) continue;
                auto ba=substitute(rows,b,a,slots);
                if (ba.cost==impossible) continue;
                retain(actions[(1<<r)|(1<<s)],{ab.cost+ba.cost,{{&a,&b,ab.reverse},{&b,&a,ba.reverse}}},24);
            }
            auto keep=std::min<size_t>(choices.size(),8);
            std::partial_sort(choices.begin(),choices.begin()+keep,choices.end(),[](const Edge& a,const Edge& b){
                return a.fit.cost<b.fit.cost;
            });
            choices.resize(keep);
        }
    }
    for (int r=0;r<count;++r) for (const auto& a:cuts[r]) {
        if (Clock::now()>=end) return {};
        for (int s=r+1;s<count;++s) for (auto b:edges.at(&a)[s])
            for (int t=r+1;t<count;++t) if (s!=t) for (auto c:edges.at(b.in)[t]) {
                auto ca=substitute(rows,*c.in,a,slots);
                if (ca.cost==impossible) continue;
                retain(actions[(1<<r)|(1<<s)|(1<<t)],{b.fit.cost+c.fit.cost+ca.cost,
                       {{&a,b.in,b.fit.reverse},{b.in,c.in,c.fit.reverse},{c.in,&a,ca.reverse}}},12);
            }
    }
    // Disjoint cycles may be required to free a column on every longest row.
    std::vector<Options> plans(1<<count);
    plans[0].emplace(0,Cycle{0,{}});
    Options complete;
    for (int mask=0;mask<(1<<count);++mask) {
        if (Clock::now()>=end) return {};
        if (plans[mask].empty()) continue;
        if (mask && (mask&critical)==critical) {
            for (const auto& entry:plans[mask]) retain(complete,entry.second,96);
            continue;
        }
        int needed=critical&~mask;
        for (const auto& [used,pool]:actions) {
            if ((used&mask) || (needed && !(used&(needed&-needed)))) continue;
            for (const auto& [prior,plan]:plans[mask]) for (const auto& [price,cycle]:pool) {
                Cycle next=plan;
                next.cost+=price;
                next.changes.insert(next.changes.end(),cycle.changes.begin(),cycle.changes.end());
                retain(plans[mask|used],std::move(next),24);
            }
        }
    }
    std::vector<Placement> result;
    std::set<LayoutKey> seen;
    int triples=0,transfers=0;
    // Preserve distinct move families even when all best transfers happen
    // to use the same low-cost seam. Lower cost wins within each family.
    std::array<std::vector<const Cycle*>,3> families;
    for (const auto& entry:complete) {
        const auto& plan=entry.second;
        bool simple=std::any_of(plan.changes.begin(),plan.changes.end(),
                                 [](const Change& change){return !change.in->length();});
        families[plan.changes.size()==3 ? 2:simple ? 0:1].push_back(&plan);
    }
    std::vector<const Cycle*> ordered;
    for (size_t i=0;ordered.size()<complete.size();++i)
        for (const auto& family:families) if (i<family.size()) ordered.push_back(family[i]);
    for (const auto* candidate:ordered) {
        const auto& plan=*candidate;
        if (Clock::now()>=end) break;
        auto proposal=rows;
        bool transfer=false;
        for (const auto& change:plan.changes) {
            proposal[change.out->row]=replace(rows,change);
            transfer|=!change.in->length();
        }
        auto placed=paired::pack(parent,proposal,width);
        if (!placed || !seen.insert(layout_key(*placed)).second) continue;
        triples+=plan.changes.size()==3;
        transfers+=transfer;
        result.push_back(std::move(*placed));
        if (result.size()==limit) break;
    }
    search_log("row-exchange cpp=",slots+2," critical=",critical," plans=",complete.size(),
               " printable=",result.size()," triples=",triples," transfers=",transfers);
    return result;
}
}
