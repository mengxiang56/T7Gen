#include "placement/row_compaction.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include <algorithm>
#include <set>
#include <tuple>

namespace stdgen::placement {
namespace {
using Clock=Config::Clock;
using Band=std::vector<Placed>;
using Order=std::vector<size_t>;
struct Shape {
    int cost;
    Band devices;
};

const std::string& left(const Placed& d,bool flip) {return flip ? d.fet.source:d.fet.drain;}
const std::string& right(const Placed& d,bool flip) {return flip ? d.fet.drain:d.fet.source;}

// Minimum number of PODE pairs for this order, allowing each device to
// reverse independently. A short row never gets a bonus for a new break.
int breaks(const Band& band,const Order& order) {
    std::array<int,2> cost{};
    for (size_t i=1;i<order.size();++i) {
        const auto& a=band[order[i-1]];
        const auto& b=band[order[i]];
        auto prev=cost;
        for (bool flip:{false,true}) {
            const auto& net=left(b,flip);
            cost[flip]=std::min(prev[0]+(right(a,false)!=net),prev[1]+(right(a,true)!=net));
        }
    }
    return std::min(cost[0],cost[1]);
}

// Try short segment relocations and island reversals only on critical
// bands. Keep the original order whenever it can fit. The ordering score
// measures changed adjacencies, not current empty space.
std::vector<Order> orders(const Band& band,int slack,Clock::time_point end) {
    Order original;
    for (size_t i=0;i<band.size();++i) original.push_back(i);
    const int base=breaks(band,original);
    std::vector<Order> result;
    if (2*base<=slack) result.push_back(original);
    if (!base || slack>=2*base+2) return result;
    std::set<std::tuple<int,int,Order>> best;
    auto consider=[&](Order seq,int distance) {
        const int gaps=breaks(band,seq);
        if (gaps>=base || 2*gaps>slack) return;
        best.emplace(gaps,distance,std::move(seq));
        if (best.size()>4) best.erase(std::prev(best.end()));
    };
    const int n=int(band.size());
    for (int length=1;length<n;++length) for (int i=0;i+length<=n;++i) {
        if (Clock::now()>=end) return {};
        if (length>1) {
            auto seq=original;
            std::reverse(seq.begin()+i,seq.begin()+i+length);
            consider(std::move(seq),length);
        }
        if (length>3) continue;
        auto tail=original;
        tail.erase(tail.begin()+i,tail.begin()+i+length);
        for (int j=0;j<=n-length;++j) if (j!=i) {
            auto seq=tail;
            seq.insert(seq.begin()+j,original.begin()+i,original.begin()+i+length);
            consider(std::move(seq),length+std::abs(j-i));
        }
    }
    for (const auto& entry:best) {
        const auto& seq=std::get<2>(entry);
        if (std::find(result.begin(),result.end(),seq)==result.end()) result.push_back(seq);
    }
    return result;
}

// A state fixes used slack and the last orientation. Retain several
// paths because the opposite band, cuts and contacts have not been seen.
std::vector<Shape> band_shapes(Band band,int slots,size_t keep,Clock::time_point end) {
    const int count=int(band.size()), slack=slots-count;
    if (!count || slack<0 || 1LL*count*(slack+1)>8192 || count>256) return {};
    std::sort(band.begin(),band.end(),[](const auto& a,const auto& b){return a.x<b.x;});
    struct Path {int cost;std::vector<std::pair<int,bool>> sites;};
    using Layer=std::vector<std::array<std::vector<Path>,2>>;
    std::vector<Shape> shapes;
    for (const auto& seq:orders(band,slack,end)) {
        Layer prev(slack+1);
        for (int i=0;i<count;++i) {
            if (Clock::now()>=end) return {};
            Layer next(slack+1);
            const auto& d=band[seq[i]];
            for (int used=0;used<=slack;++used) for (bool flip:{false,true}) {
                if (d.fet.source==d.fet.drain && flip!=d.flipped) continue;
                const int col=2*(i+used);
                int move=std::abs(col-d.x)/2+3*(col!=d.x)+6*(flip!=d.flipped);
                auto& paths=next[used][flip];
                if (!i) {paths.push_back({move,{{col,flip}}});continue;}
                struct Choice {int cost;const Path* parent;};
                std::vector<Choice> choices;
                const auto& last=band[seq[i-1]];
                for (int gap=0;gap<=std::min(12,used);++gap) {
                    if (gap==1) continue;
                    for (bool prior:{false,true}) {
                        const auto& net=right(last,prior);
                        if (!gap && net!=left(d,flip)) continue;
                        int split=gap && last.x+2==d.x ? (n7::rail(net) ? 4:20):0;
                        for (const auto& path:prev[used-gap][prior])
                            choices.push_back({path.cost+move+split+2*(gap!=0),&path});
                    }
                }
                std::stable_sort(choices.begin(),choices.end(),[](auto& a,auto& b){return a.cost<b.cost;});
                if (choices.size()>keep) choices.resize(keep);
                for (const auto& choice:choices) {
                    auto& path=paths.emplace_back(*choice.parent);
                    path.cost=choice.cost;
                    path.sites.emplace_back(col,flip);
                }
            }
            prev=std::move(next);
        }
        std::vector<const Path*> best;
        for (const auto& states:prev) for (const auto& paths:states)
            for (const auto& path:paths) best.push_back(&path);
        std::stable_sort(best.begin(),best.end(),[](auto* a,auto* b){return a->cost<b->cost;});
        if (best.size()>keep) best.resize(keep);
        for (auto* path:best) {
            auto& shape=shapes.emplace_back(Shape{path->cost,{}});
            for (int i=0;i<count;++i) {
                auto& d=shape.devices.emplace_back(band[seq[i]]);
                std::tie(d.x,d.flipped)=path->sites[i];
            }
        }
    }
    std::stable_sort(shapes.begin(),shapes.end(),[](auto& a,auto& b){return a.cost<b.cost;});
    if (shapes.size()>keep) shapes.resize(keep);
    return shapes;
}

int gate_cost(const Band& lower,const Band& upper) {
    int cost=0;
    auto it=upper.begin();
    for (const auto& d:lower) {
        while (it!=upper.end() && it->x<d.x) ++it;
        if (it==upper.end()) break;
        if (it->x==d.x) cost+=it->fet.gate==d.fet.gate ? -16:16;
    }
    return cost;
}

struct Row {Band n,p;int cost;};
std::vector<Row> row_options(const Placement& original,int slots,size_t keep,Clock::time_point end) {
    auto n=band_shapes(original.n,slots,keep,end);
    if (n.empty()) return {};
    auto p=band_shapes(original.p,slots,keep,end);
    std::vector<std::tuple<int,size_t,size_t>> pairs;
    for (size_t i=0;i<n.size();++i) for (size_t j=0;j<p.size();++j)
        pairs.emplace_back(n[i].cost+p[j].cost+gate_cost(n[i].devices,p[j].devices),i,j);
    std::sort(pairs.begin(),pairs.end());
    std::vector<Row> result;
    for (auto [cost,i,j]:pairs) {
        if (Clock::now()>=end) return {};
        Placement row{n[i].devices,p[j].devices,2*slots};
        if (!n7::supply_gates_connected(row)) continue;
        n7::RowGeometry g;
        n7::draw(g,row,{});
        std::string reason;
        if (!n7::budget_od(g,row,reason)) continue;
        result.push_back({std::move(row.n),std::move(row.p),cost});
        if (result.size()==keep) break;
    }
    return result;
}
}

std::vector<Placement> compact_rows(const Placement& base,int rows,int width,size_t limit,Clock::time_point end) {
    if (!limit || rows<1 || width<2 || width%2 || width>base.width || !base.fixed_cpo.empty() ||
        std::min(base.n.size(),base.p.size())<size_t(rows)) return {};
    for (const auto* band:{&base.n,&base.p}) for (const auto& d:*band)
        if (d.row<0 || d.row>=rows) return {};
    const size_t keep=std::clamp<size_t>(limit,12,24);
    std::vector<std::vector<Row>> options;
    struct Assembly {int cost=0;std::vector<size_t> choices;};
    std::vector<Assembly> beam(1);
    for (int r=0;r<rows;++r) {
        const auto& choices=options.emplace_back(row_options(n7::row_view(base,r),width/2,keep,end));
        if (choices.empty()) return {};
        std::vector<Assembly> next;
        for (const auto& prior:beam) for (size_t j=0;j<choices.size();++j) {
            auto& candidate=next.emplace_back(prior);
            const auto& row=choices[j];
            candidate.choices.push_back(j);
            candidate.cost+=row.cost;
            if (r) {
                const auto& below=options[r-1][prior.choices.back()];
                candidate.cost+=gate_cost(r%2 ? below.p:below.n,r%2 ? row.p:row.n)/4;
            }
        }
        const size_t retain=std::min(keep,next.size());
        std::partial_sort(next.begin(),next.begin()+retain,next.end(),[](const auto& a,const auto& b){
            return std::tie(a.cost,a.choices)<std::tie(b.cost,b.choices);
        });
        next.resize(retain);
        beam=std::move(next);
    }
    std::vector<Placement> result;
    for (const auto& entry:beam) {
        if (Clock::now()>=end) break;
        Placement p{{},{},width};
        p.reported_width=width+1;
        p.packed_rows=true;
        p.route_seeds=base.route_seeds;
        for (int r=0;r<rows;++r) {
            const auto& row=options[r][entry.choices[r]];
            for (const auto* band:{&row.n,&row.p}) for (auto d:*band) {
                d.row=r;
                (d.fet.pmos ? p.p:p.n).push_back(std::move(d));
            }
        }
        result.push_back(std::move(p));
        if (result.size()==limit) break;
    }
    return result;
}
}
