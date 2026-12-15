#include "placement/paired_model.hpp"
#include "placement/row_trails.hpp"
#include "tech/tsmc7/multirow.hpp"
#include "tech/tsmc7/islands.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include "search_log.hpp"
#include <cmath>
#include <numeric>
#include <map>
#include <random>
#include <set>

namespace stdgen::placement {
namespace paired {
// Each odd product vertex needs one trail end. Reassigning
// equivalent gates can eliminate several such ends before row assignment.
void couple(Trail& edges,const Dual& graph,std::mt19937& rng) {
    int n=graph.ids.size();
    std::vector<int> degree(n*n);
    std::vector<std::vector<size_t>> same(n);
    int score=0;
    auto adjust=[&](const Column& c,int delta) {
        for (int f:{0,1}) {
            auto [a,b]=c.end(f);
            int& d=degree[a*n+b];
            score-=30*(d%2)+5*(d>0);
            d+=delta;
            score+=30*(d%2)+5*(d>0)-delta*graph.match(a,b);
        }
    };
    for (size_t j=0;j<edges.size();++j) {
        same[edges[j].devices[1].gate].push_back(j);
        adjust(edges[j],1);
    }
    int best=score;
    auto winner=edges;
    const int steps=int(edges.size())*160;
    for (int i=0;i<steps;++i) {
        auto& a=edges[rng()%edges.size()];
        auto& options=same[a.devices[1].gate];
        auto& b=edges[options[rng()%options.size()]];
        auto x=a,y=b;
        int prior=score;
        adjust(a,-1);
        if (&a!=&b) adjust(b,-1);
        std::swap(a.devices[1],b.devices[1]);
        if (&a==&b || rng()%2) std::swap(a.devices[1].net[0],a.devices[1].net[1]);
        if (&a!=&b && rng()%2) std::swap(b.devices[1].net[0],b.devices[1].net[1]);
        adjust(a,1);
        if (&a!=&b) adjust(b,1);
        if (score<best) {
            best=score;
            winner=edges;
        } else if (score>prior && std::generate_canonical<double,32>(rng)>=
                   std::exp((prior-score)/(50.*std::exp(-4.*i/steps)))) {
            adjust(a,-1);
            if (&a!=&b) adjust(b,-1);
            a=x;b=y;
            adjust(a,1);
            if (&a!=&b) adjust(b,1);
        }
    }
    edges=std::move(winner);
}

Cover seed_cover(Trail edges,int rows,std::mt19937& rng) {
    Cover cover(rows);
    std::map<Ends,int> degree;
    for (auto& edge:edges) for (int f:{0,1}) ++degree[edge.end(f)];
    while (!edges.empty()) {
        auto& row=*std::min_element(cover.begin(),cover.end(),[](auto& a,auto& b){return a.size()<b.size();});
        bool start=true;
        while (!edges.empty()) {
            size_t at=0;
            int flip=0,best=-1;
            for (size_t j=0;j<edges.size();++j) for (int f:{0,1}) {
                auto left=edges[j].end(f);
                if (!start && left!=row.back().end(1)) continue;
                int score=(start && degree[left]%2 ? 16:0)+int(rng()%16);
                if (score>best) {at=j;flip=f;best=score;}
            }
            if (best<0) break;
            auto edge=edges[at];
            if (flip) edge.reverse();
            row.push_back(edge);
            edges[at]=edges.back();
            edges.pop_back();
            --degree[edge.end(0)];--degree[edge.end(1)];
            start=false;
        }
    }
    for (auto& row:cover) if (row.empty()) {
        auto& longest=*std::max_element(cover.begin(),cover.end(),[](auto& a,auto& b){return a.size()<b.size();});
        auto cut=longest.begin()+longest.size()/2;
        row.assign(cut,longest.end());
        longest.erase(cut,longest.end());
    }
    return cover;
}

PairGroups components(const Dual& graph) {
    std::vector<int> owner(graph.ids.size());
    std::iota(owner.begin(),owner.end(),0);
    for (const auto& band:graph.bands) for (const auto& edge:band) {
        auto [a,b]=edge.net;
        if (graph.signal[a] && graph.signal[b] && owner[a]!=owner[b]) {
            const int first=owner[a],second=owner[b];
            std::replace(owner.begin(),owner.end(),first,second);
        }
    }
    std::map<int,std::array<std::vector<Edge>,2>> partition;
    for (const auto& band:graph.bands) for (const auto& edge:band) {
        int group=-1;
        for (int v:edge.net) if (graph.signal[v]) group=owner[v];
        partition[group][edge.fet->pmos].push_back(edge);
    }
    // A rail-only transistor can be inserted into the complementary
    // group that needs one more occurrence of this gate. A fully shorted
    // gate has its own local strap, so it only requires a local peer.
    auto rails=partition.find(-1);
    if (rails!=partition.end()) {
        for (auto& [key,pair]:partition) if (key>=0 && pair[0].size()!=pair[1].size()) {
            int side=pair[0].size()<pair[1].size() ? 0:1;
            auto& choices=rails->second[side];
            auto label=[](const Edge& e){return n7::local_short(*e.fet) ? -1:e.gate;};
            std::map<int,int> demand;
            for (auto& e:pair[1-side]) ++demand[label(e)];
            for (auto& e:pair[side]) --demand[label(e)];
            while (pair[0].size()!=pair[1].size()) {
                auto it=std::find_if(choices.begin(),choices.end(),[&](const Edge& e) {
                    return demand[label(e)]>0;
                });
                if (it==choices.end()) return {};
                --demand[label(*it)];
                pair[side].push_back(*it);
                choices.erase(it);
            }
        }
    }
    PairGroups groups;
    for (auto& [key,pair]:partition) {
        if (pair[0].size()!=pair[1].size()) return {};
        if (pair[0].empty()) continue;
        groups.push_back(std::move(pair));
    }
    return groups;
}

Cover clustered_cover(const Dual& graph,const PairGroups& groups,int rows,std::mt19937& rng) {
    auto piece=graph;
    std::vector<Trail> segments;
    for (auto& group:groups) {
        piece.bands=group;
        auto edges=piece.pair(rng);
        couple(edges,graph,rng);
        auto samples=seed_cover(edges,1,rng);
        segments.push_back(std::move(samples.front()));
    }
    std::shuffle(segments.begin(),segments.end(),rng);
    std::stable_sort(segments.begin(),segments.end(),[](const auto& a,const auto& b){return a.size()>b.size();});
    Cover cover(rows);
    for (const auto& segment:segments) {
        auto& row=*std::min_element(cover.begin(),cover.end(),[](auto& a,auto& b){return a.size()<b.size();});
        row.insert(row.end(),segment.begin(),segment.end());
    }
    return cover;
}

struct Span {
    int lo=std::numeric_limits<int>::max(),hi=-1,first=-1,last=-1,first_gate=-1,last_gate=-1,first_diff=-1,last_diff=-1;
    void add(int col,int row) {
        auto& a=col%2 ? first_gate:first_diff;
        auto& b=col%2 ? last_gate:last_diff;
        if (a<0 || a>col) a=col;
        b=std::max(b,col);
        lo=std::min(lo,col);
        hi=std::max(hi,col);
        if (first<0) first=row;
        last=row;
    }
};
Cost measure(const Dual& graph,const Cover& rows,int crossing_weight,Placement* out,bool fragments) {
    std::vector<Span> spans(graph.ids.size());
    Cost cost;
    std::vector<int> prior;
    int shortest=std::numeric_limits<int>::max();
    for (size_t r=0;r<rows.size();++r) {
        int x=0;
        const auto& row=rows[r];
        std::vector<int> gates;
        for (size_t j=0;j<row.size();++j) {
            auto& column=row[j];
            if (j && row[j-1].end(1)!=column.end(0)) {x+=4;++cost.breaks;}
            else if (fragments && j && n7::local_short(*row[j-1].devices[0].fet) && n7::local_short(*column.devices[0].fet))
                cost.wire+=80;
            for (auto& e:column.devices) {
                if (out) {
                    auto& band=e.fet->pmos ? out->p:out->n;
                    band.push_back({*e.fet,x,graph.ids.at(e.fet->drain)!=e.net[0],int(r)});
                }
                if (graph.signal[e.gate]) spans[e.gate].add(x+1,r);
                for (int f:{0,1}) if (graph.signal[e.net[f]]) spans[e.net[f]].add(x+2*f,r);
            }
            int g=column.devices[r%2].gate;
            if (x<int(prior.size()) && prior[x]==g && graph.signal[g]) cost.wire-=8;
            gates.resize(x+1,-1);
            gates[x]=column.devices[1-r%2].gate;
            x+=2;
        }
        prior=std::move(gates);
        cost.width=std::max(cost.width,x/2);
        shortest=std::min(shortest,x/2);
        if (out) out->width=2*cost.width;
    }
    // A one-site recess is printable. Larger differences can force
    // additional FILL3 islands or make a row impossible to terminate.
    if (fragments && rows.size()>2) cost.wire+=45*std::max(0,cost.width-shortest-1);
    std::vector<int> cut(2*cost.width+1);
    for (auto span:spans) if (span.first>=0) {
        cost.wire+=span.hi-span.lo+crossing_weight*(span.last-span.first);
        if (fragments && span.first_diff>=0 && span.first_gate>=0) {
            int gap=std::max(0,std::max(span.first_gate-span.last_diff,span.first_diff-span.last_gate));
            cost.wire+=3*gap;
        }
        ++cut[span.lo];--cut[span.hi];
    }
    int active=0;
    for (int v:cut) {
        active+=v;
        int excess=std::max(0,active-int(rows.size())*3);
        cost.wire+=excess*excess;
    }
    return cost;
}


void mutate(Cover& state,std::mt19937& rng,bool coupled,const Dual* group) {
    auto& a=state[rng()%state.size()];
    auto& b=state[rng()%state.size()];
    size_t i=rng()%a.size(),j=rng()%a.size();
    if (i>j) std::swap(i,j);
    ++j;
    auto roll=rng()%10;
    if (coupled && roll<9) {
        auto seam=[&](const Trail& t,size_t k) {
            if (!k || k==t.size()) return true;
            if (t[k].end(0)!=t[k-1].end(1)) return true;
            if (group) {
                auto [u,v]=t[k].end(0);
                return !group->signal[u] && !group->signal[v];
            }
            return n7::rail(t[k].devices[0].fet->drain) && n7::rail(t[k].devices[0].fet->source);
        };
        if (group) while (i && !seam(a,i)) --i;
        auto pivot=a[i].end(0);
        std::vector<size_t> cuts;
        for (size_t k=0;k<a.size();++k) {
            if (a[k].end(1)==pivot || seam(a,k+1)) cuts.push_back(k+1);
        }
        j=cuts[rng()%cuts.size()];
        if (i>j) std::swap(i,j);
        if (i==j) return;
        if (roll<4) {
            std::reverse(a.begin()+i,a.begin()+j);
            for (size_t k=i;k<j;++k) a[k].reverse();
            return;
        }
        if (j-i==a.size()) return;
        Trail moved(a.begin()+i,a.begin()+j);
        a.erase(a.begin()+i,a.begin()+j);
        cuts.clear();
        for (size_t k=0;k<=b.size();++k) {
            if ((k<b.size() && b[k].end(0)==moved.back().end(1)) ||
                (k && b[k-1].end(1)==moved.front().end(0)) || seam(b,k))
                cuts.push_back(k);
        }
        auto insert=b.begin()+cuts[rng()%cuts.size()];
        b.insert(insert,moved.begin(),moved.end());
    } else if (roll<3) {
        std::reverse(a.begin()+i,a.begin()+j);
        for (size_t k=i;k<j;++k) a[k].reverse();
    } else if (roll<5) {
        auto& edge=a[i].devices[rng()%2];
        auto& other=b[rng()%b.size()].devices[edge.fet->pmos];
        if (edge.gate==other.gate && rng()%2) std::swap(edge,other);
        else std::swap(edge.net[0],edge.net[1]);
    } else if (roll<7) {
        std::swap(a[i],b[rng()%b.size()]);
    } else {
        if (roll==7) j=i+1;
        if (j-i==a.size()) return;
        Trail moved(a.begin()+i,a.begin()+j);
        a.erase(a.begin()+i,a.begin()+j);
        auto insert=b.begin()+rng()%(b.size()+1);
        b.insert(insert,moved.begin(),moved.end());
    }
}
}

std::vector<Placement> paired_trail_candidates(const Cell& cell,const Config& cfg,
                                                const PlacementFeedback& budget,unsigned seed) {
    // A full product path has a transistor of each polarity at every site.
    // Shorter bands may have one recessed boundary. Other contours stay
    // with the general row trail and block searches.
    if (cfg.rows<2 || cfg.fixed_width_nm || cell.devices.size()<4 || cell.devices.size()>256) return {};
    using namespace paired;
    using Clock=Config::Clock;
    auto stop=[&] {return Clock::now()>=budget.deadline || (budget.cancelled && budget.cancelled());};
    if (stop()) return {};
    Dual graph(cell);
    if (graph.bands[0].size()!=graph.bands[1].size()) return {};
    const int target=(int(graph.bands[0].size())+cfg.rows-1)/cfg.rows;
    // Separate the uninterrupted lower envelope from other geometries.
    // Keep all contours by width, so a promising wider trail with fewer
    // access bottlenecks can advance even when no whole walk was found.
    bool continuous=n7::diffusion_lower_bound(cell)/n7::pitch<=(target+2)*cfg.rows;

    auto materialize=[&](const Pool& pool,bool probe=false) {
        std::multimap<long long,Placement> ranked;
        for (auto& [cost,cover]:pool) {
            if (stop()) break;
            Placement p{{},{},0};
            measure(graph,cover,24,&p);
            p.reported_width=p.width+1;
            p.packed_rows=p.from_row_trails=true;
            bool valid=true;
            std::string reason;
            for (int r=0;r<cfg.rows && valid;++r) {
                auto row=n7::row_view(p,r);
                n7::RowGeometry geo;
                n7::draw(geo,row,{});
                valid=n7::supply_gates_connected(row) && n7::budget_od(geo,row,reason);
            }
            if (!valid) continue;
            auto contour=p;
            contour.plan_contacts=contour.extend_pode=true;
            bool rejected=false;
            auto in=n7::prepare_row_route(cell,contour,cfg,rejected);
            if (!in || n7::compulsory_cut_failure(*in,reason) ||
                (probe && n7::gate_landing_failure(*in,reason))) continue;
            ranked.emplace(n7::routing_pressure(*in)+3*n7::contact_demand(*in)+cost,std::move(p));
        }
        return ranked;
    };
    auto deposit=[](Pool& pool,int value,const Cover& state) {
        if (pool.size()>=32 && value>=pool.rbegin()->first) return;
        if (!pool.count(value)) pool.emplace(value,state);
        if (pool.size()>32) pool.erase(std::prev(pool.end()));
    };
    auto groups=components(graph);
    int steps=std::min(22000,int(1800000/cell.devices.size()));
    Bank bank=segment_bank(graph,groups,cfg.rows,continuous,steps,seed,budget);
    if (stop()) return {};
    const bool segmented=!bank.empty();
    if (!segmented && cfg.rows>2) return {};
    std::vector<Placement> result;
    std::mt19937 rng(seed);
    auto walk=[&](bool optimize,bool clustered) {
        Pool uninterrupted;
        const int crossing_weight=optimize ? 24:15;
        for (int round=0;round<(clustered ? 6:10);++round) {
            auto edges=graph.pair(rng);
            bool coupled=clustered || (optimize && round%4!=0);
            if (coupled) couple(edges,graph,rng);
            auto state=clustered ? clustered_cover(graph,groups,cfg.rows,rng):
                                   seed_cover(std::move(edges),cfg.rows,rng);
            auto score=measure(graph,state,crossing_weight);
            int ordinal=round+(clustered ? 10:0);
            int weight=ordinal%3==0 ? 80:ordinal%3==1 ? 30:12;
            for (int i=0;i<steps;++i) {
                if (i%64==0 && stop()) return;
                auto next=state;
                mutate(next,rng,coupled,clustered ? &graph:nullptr);
                auto cost=measure(graph,next,crossing_weight);
                int delta=cost.energy(weight)-score.energy(weight);
                double t=std::exp(-5.*i/steps)*(coupled ? 29:150);
                if (delta>0 && std::generate_canonical<double,32>(rng)>=std::exp(-delta/t)) continue;
                state=std::move(next);
                score=cost;
                if ((i || !optimize) && ((!coupled && i<steps/3) || delta==0)) continue;
                if (continuous && cost.width==target && !cost.breaks) deposit(uninterrupted,cost.wire,state);
                if (optimize) deposit(bank[cost.width],cost.wire+cost.breaks*8,state);
            }
        }
        for (auto& entry:materialize(uninterrupted)) {
            result.push_back(std::move(entry.second));
            if (result.size()==4) break;
        }
    };
    if (!segmented) walk(true,false);
    if (stop() || !result.empty()) return result;
    if (!segmented && continuous) {
        auto saved=rng;
        rng.seed(seed);
        walk(false,false);
        rng=saved;
        if (stop() || !result.empty()) return result;
    }
    if (!segmented && groups.size()>=size_t(cfg.rows*2)) {
        walk(true,true);
        if (stop() || !result.empty()) return result;
    }
    // Probe with the same route planner as tile assembly. Probe trees are
    // suggestions only. Whole-cell routing must validate every imported tree.
    struct Pilot {
        Placement p;
        size_t missed;
        long long cost;
    };
    std::vector<Pilot> pilots;
    size_t strata=0;
    for (auto& [width,pool]:bank) {
        if (strata>=(segmented ? 5u:6u)) break;
        auto ranked=materialize(pool,segmented);
        if (ranked.empty()) continue;
        ++strata;
        size_t tried=0;
        for (auto& [cost,shape]:ranked) {
            if (stop() || tried++==(segmented ? 12u:8u)) break;
            auto model=shape;
            model.plan_contacts=model.extend_pode=true;
            auto until=std::min(budget.deadline,Clock::now()+std::chrono::milliseconds(400));
            auto forest=n7::route_whole(cell,model,cfg,seed,until,nullptr,nullptr,nullptr,{},nullptr,n7::RouteEffort::Local);
            size_t missing=std::count_if(forest.begin(),forest.end(),
                                      [](const NetRoute& n){return !n.connected;});
            if (forest.empty()) continue;
            shape.route_seeds=std::make_shared<const std::vector<NetRoute>>(std::move(forest));
            pilots.push_back({std::move(shape),missing,cost});
        }
    }
    if (pilots.empty()) return {};
    if (segmented) {
        std::stable_sort(pilots.begin(),pilots.end(),[](auto& a,auto& b){
            return std::tie(a.missed,a.p.width,a.cost)<std::tie(b.missed,b.p.width,b.cost);
        });
        // Reassess the cheapest pilots with a partially inherited route.
        std::map<int,int> assessed;
        for (auto& m:pilots) {
            if (stop() || m.missed>pilots.front().missed+3 || assessed[m.p.width]++>=2) continue;
            auto model=m.p;
            model.plan_contacts=model.extend_pode=true;
            auto until=std::min(budget.deadline,Clock::now()+std::chrono::milliseconds(680));
            auto forest=n7::route_whole(cell,model,cfg,seed,until,nullptr,nullptr,nullptr,{},nullptr,n7::RouteEffort::Screen,
                                       nullptr,nullptr,model.route_seeds.get());
            if (forest.empty()) continue;
            size_t missing=std::count_if(forest.begin(),forest.end(),[](const NetRoute& n){return !n.connected;});
            if (missing>=m.missed) continue;
            m.p.route_seeds=std::make_shared<const std::vector<NetRoute>>(std::move(forest));
            m.missed=missing;
        }
        std::stable_sort(pilots.begin(),pilots.end(),[](auto& a,auto& b){
            return std::tie(a.missed,a.p.width,a.cost)<std::tie(b.missed,b.p.width,b.cost);
        });
    } else {
        std::stable_sort(pilots.begin(),pilots.end(),[](auto& a,auto& b){
            return std::tie(a.missed,a.cost,a.p.width)<std::tie(b.missed,b.cost,b.p.width);
        });
    }
    std::set<int> used;
    std::vector<size_t> pool;
    for (size_t i=0;i<pilots.size();++i)
        if (pilots[i].missed<=pilots[0].missed+1 && used.insert(pilots[i].p.width).second) pool.push_back(i);
    for (size_t i=0;i<pilots.size() && (!segmented || pilots[i].missed<=pilots[0].missed+1) && pool.size()<6;++i)
        if (std::find(pool.begin(),pool.end(),i)==pool.end()) pool.push_back(i);
    // A large deficit is an uncertain predictor. Keep a width and a
    // routing leader, but leave time to screen independent block orders.
    if (pilots.front().missed*4>pilots.front().p.route_seeds->size() && pool.size()>2) {
        auto narrow=*std::min_element(pool.begin(),pool.end(),[&](size_t a,size_t b){
            return pilots[a].p.width<pilots[b].p.width;
        });
        if (pool.front()!=narrow) pool[1]=narrow;
        pool.resize(2);
    }
    for (size_t i:pool) {
        auto& m=pilots[i];
        search_log("dual-rank cpp=",m.p.width/2+2," missing=",m.missed," cost=",m.cost);
        result.push_back(std::move(m.p));
    }
    return result;
}
}
