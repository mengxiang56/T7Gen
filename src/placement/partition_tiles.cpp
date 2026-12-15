#include "placement/tile_frontier.hpp"
#include "placement/cone_tiles.hpp"
#include "placement/area_seeds.hpp"
#include "placement/h240_blocks.hpp"
#include "placement/placement_internal.hpp"
#include "placement/row_trails.hpp"
#include "placement/paired_model.hpp"
#include "placement/route_feedback.hpp"
#include "placement/sa_global.hpp"
#include "placement/single_block.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include "search_log.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <future>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <string_view>

namespace stdgen::placement {
using Clock=Config::Clock;
bool tiles::stopped(const PlacementFeedback& feedback) {
    return Clock::now()>=feedback.deadline || (feedback.cancelled && feedback.cancelled());
}

using tiles::stopped;
namespace {
// Keep every non-rail S/D component intact. Gate loads are hyperedges;
// co-locating all fanouts often saves considerably more than a short wire.
struct Component {
    std::vector<size_t> devices;
    std::vector<int> signals;
    std::array<int,2> size{};
};

} // namespace

std::vector<Cell> split_tile_cells(const Cell& cell,int rows,unsigned seed,const PlacementFeedback& budget,bool hierarchical) {
    if (rows<2 || rows>4 || stopped(budget)) return {};
    std::map<std::string,int> ids;
    std::vector<int> parent(cell.devices.size());
    std::iota(parent.begin(),parent.end(),0);
    auto root=[&](int i) {
        while (parent[i]!=i) {parent[i]=parent[parent[i]];i=parent[i];}
        return i;
    };
    std::map<std::string,int> owner;
    for (size_t i=0;i<cell.devices.size();++i) {
        const auto& d=cell.devices[i];
        for (auto* n:{&d.drain,&d.source}) if (!is_supply(*n)) {
            auto it=owner.emplace(*n,i).first;
            parent[root(i)]=root(it->second);
        }
    }
    std::vector<Component> blocks;
    std::map<int,size_t> assigned;
    for (size_t i=0;i<cell.devices.size();++i) {
        auto [it,created]=assigned.emplace(root(i),blocks.size());
        if (created) blocks.emplace_back();
        auto& b=blocks[it->second];
        b.devices.push_back(i);
        const auto& d=cell.devices[i];
        ++b.size[d.pmos];
        for (auto* n:{&d.gate,&d.drain,&d.source}) if (!is_supply(*n))
            b.signals.push_back(ids.emplace(*n,ids.size()).first->second);
    }
    if (blocks.size()<size_t(2*rows) || blocks.size()>(hierarchical ? 256:96)) return {};
    for (auto& b:blocks) {
        std::sort(b.signals.begin(),b.signals.end());
        b.signals.erase(std::unique(b.signals.begin(),b.signals.end()),b.signals.end());
    }
    std::vector<int> state(blocks.size()),best;
    std::vector<unsigned> masks(ids.size());
    std::vector<std::array<int,2>> load(rows);
    std::vector<int> degree(ids.size());
    for (const auto& d:cell.devices) if (!is_supply(d.gate)) ++degree[ids.at(d.gate)];
    auto cost=[&] {
        std::fill(masks.begin(),masks.end(),0);
        std::fill(load.begin(),load.end(),std::array<int,2>{});
        for (size_t i=0;i<blocks.size();++i) {
            int r=state[i];
            for (int net:blocks[i].signals) masks[net]|=1u<<r;
            for (int p:{0,1}) load[r][p]+=blocks[i].size[p];
        }
        int score=0,peak=0;
        for (auto pair:load) {
            if (!std::min(pair[0],pair[1])) return 1000000;
            peak=std::max({peak,pair[0],pair[1]});
            score+=16*std::abs(pair[0]-pair[1]);
            int imbalance=std::abs((pair[0]+pair[1])*rows-int(cell.devices.size()))/rows;
            score+=imbalance*imbalance/3;
        }
        for (size_t j=0;j<masks.size();++j) if (auto mask=masks[j];mask&(mask-1)) {
            // Keep small gate loads with their driver. A split turns a
            // local gate connection into a long cross-row route.
            if (rows>2 && degree[j] && degree[j]<=2) score+=20;
            int first=rows,last=-1;
            for (int r=0;r<rows;++r) if (mask&(1u<<r)) {
                first=std::min(first,r);
                last=r;
                score+=60;
            }
            score+=10*(last-first)-60;
        }
        if (hierarchical) {
            // Each hyperedge spanning a boundary requires a distinct vertical channel.
            // Penalize concentrated demand and uneven complementary row occupancy.
            for (int r=1;r<rows;++r) {
                const unsigned left=(1u<<r)-1;
                int demand=0;
                for (unsigned m:masks) demand+=bool(m&left) && bool(m&~left);
                score+=demand*demand*2;
            }
            for (const auto& l:load) {
                const int overload=std::max(0,(l[0]+l[1])*rows-int(cell.devices.size()));
                score+=4*overload/rows;
            }
        }
        return score+6*peak;
    };
    std::mt19937 rng(seed);
    int minimum=1000000;
    for (int k=0;k<12;++k) {
        for (size_t i=0;i<state.size();++i) state[i]=i%rows;
        std::shuffle(state.begin(),state.end(),rng);
        int current=cost();
        for (int i=0;i<4000;++i) {
            if (!(i%64) && stopped(budget)) return {};
            size_t a=rng()%state.size(),b=rng()%state.size();
            int x=state[a],y=state[b];
            if (a!=b && rng()%2) std::swap(state[a],state[b]);
            else state[a]=rng()%rows;
            int next=cost();
            if (next<minimum) {minimum=next;best=state;}
            double temperature=120.0*std::exp(-5.0*i/4000);
            if (next<=current || std::generate_canonical<double,32>(rng)<std::exp((current-next)/temperature))
                current=next;
            else {state[a]=x;state[b]=y;}
        }
    }
    if (best.empty()) return {};
    state=best;
    cost();
    // Skip partitions with little isolation. Ordinary whole-cell placement
    // retains its own search budget on highly entangled cells.
    int crossings=0;
    for (auto m:masks) crossings+=bool(m&(m-1));
    if (crossings>3*(rows-1) && !(hierarchical && cell.devices.size()>80)) return {};
    std::vector<Cell> result(rows);
    for (auto& part:result) part.name=cell.name;
    for (size_t i=0;i<blocks.size();++i) for (size_t d:blocks[i].devices)
        result[state[i]].devices.push_back(cell.devices[d]);
    const std::set<std::string> ports(cell.pins.begin(),cell.pins.end());
    for (const auto& [name,id]:ids) {
        auto m=masks[id];
        if (!(m&(m-1)) && !ports.count(name)) continue;
        for (int r=0;r<rows;++r) if (m&(1u<<r)) result[r].pins.push_back(name);
    }
    search_log("partition-tiles groups=",rows," crossing_signals=",crossings," components=",blocks.size());
    return result;
}

namespace tiles {
// Preserve the routing leaders, then reserve space for the missing vs.
// width frontier. Equal-width ties prefer more reusable complete trees
// and a cheaper contact plan. A narrow profile is useful even before
// its last local net is solved: the crossing wires change after joining.
void retain_frontier(std::vector<Profile>& pool) {
    constexpr size_t leaders=10;
    if (pool.size()<=leaders) return;
    auto reusable=[](const Profile& entry) {
        const auto& trees=entry.p.route_seeds;
        return trees && trees->size()>entry.missing ? trees->size()-entry.missing:0;
    };
    std::map<int,size_t> best;
    for (size_t i=0;i<pool.size();++i) {
        auto [pos,fresh]=best.emplace(pool[i].p.width,i);
        auto& j=pos->second;
        if (!fresh && j>=leaders && pool[i].missing==pool[j].missing && reusable(pool[i])>reusable(pool[j])) j=i;
    }
    std::vector<size_t> extra;
    size_t missing=std::numeric_limits<size_t>::max();
    for (auto [width,i]:best) if (pool[i].missing<missing) {
        missing=pool[i].missing;
        if (i>=leaders) extra.push_back(i);
        if (!missing || extra.size()>=4) break;
    }
    std::sort(extra.begin(),extra.end());
    size_t end=leaders;
    for (auto i:extra) {
        if (i!=end) pool[end]=std::move(pool[i]);
        ++end;
    }
    pool.resize(end);
}

bool printable_row(const Placement& row) {
    if (!n7::supply_gates_connected(row)) return false;
    n7::RowGeometry g;
    n7::draw(g,row,{});
    std::string reason;
    return n7::budget_od(g,row,reason);
}

bool printable(const Placement& tile) {
    return printable_row(n7::row_view(tile,0)) && printable_row(n7::row_view(tile,1));
}

Profile profile(Placement p) {
    Profile out{std::move(p),{}};
    for (auto* band:{&out.p.n,&out.p.p}) for (const auto& d:*band) {
        int x=d.x;
        for (auto* net:{d.flipped ? &d.fet.source:&d.fet.drain,&d.fet.gate,
                        d.flipped ? &d.fet.drain:&d.fet.source}) {
            if (!is_supply(*net)) {
                auto& s=out.spans.try_emplace(*net,x,x).first->second;
                s.first=std::min(s.first,x);s.second=std::max(s.second,x);
            }
            ++x;
        }
    }
    std::vector<int> delta(out.p.width+2);
    for (const auto& entry:out.spans) {
        auto [a,b]=entry.second;
        delta[a]++;delta[b]--;
    }
    int cut=0;
    for (int d:delta) {
        cut+=d;
        out.cost+=cut*cut+20*std::max(0,cut-4);
    }
    return out;
}

std::vector<Profile> tile_pool(const Cell& cell,Config cfg,const PlacementFeedback& budget,unsigned seed,bool diverse,bool balance,
                               const std::map<std::string,size_t>& owner) {
    cfg.rows=2;
    BlockAlternatives alternatives;
    const auto groups=components_for_h240(cell,2);
    for (const auto& ids:groups) {
        if (stopped(budget)) return {};
        Cell part{cell.name,cell.pins,{}};
        for (auto id:ids) part.devices.push_back(cell.devices[id]);
        auto choices=local_candidates(part,cell,cfg,&budget,alternatives.size());
        if (choices.empty()) {alternatives.clear();break;}
        alternatives.push_back(std::move(choices));
    }
    std::vector<Profile> pool;
    auto consider=[&](Placement p,int preference=0) {
        p.plan_contacts=p.extend_pode=p.packed_rows=true;
        if (!printable(p)) return;
        bool rejected=false;std::string reason;
        auto in=n7::prepare_row_route(cell,p,cfg,rejected);
        if (!in || n7::compulsory_cut_failure(*in,reason)) return;
        auto shape=profile(std::move(p));
        shape.cost+=n7::contact_demand(*in)+preference+(balance ? 8*shape.p.width:0);
        pool.push_back(std::move(shape));
    };
    if (!alternatives.empty()) {
        std::vector<int> assignment;
        int delta=0;
        for (const auto& choices:alternatives) {
            assignment.push_back(delta>0);
            delta+=(delta>0 ? -1:1)*choices.front().width;
        }
        // Reserve part of the existing restart budget for connected
        // diffusion components. All starts share one deduplicated pool.
        const auto starts=balance ? diffusion_assignments(cell,groups,budget):std::vector<std::vector<int>>{};
        std::set<PackingKey> submitted;
        const size_t rounds=diverse ? 8:balance ? 6:3;
        const size_t flexible=rounds-std::min(starts.size(),rounds/2);
        for (size_t i=0;i<rounds && !stopped(budget);++i) {
            const bool locked=i>=flexible;
            const bool fanout=locked || diverse || i%2;
            const auto& rows=locked ? starts[i-flexible]:assignment;
            auto options=sa_candidates(cell,alternatives,rows,cfg,budget,
                seed+unsigned(locked ? i-flexible:diverse ? i:i/2),locked ? 3:diverse ? 1:12,
                submitted,fanout,!locked && diverse && i%4==3,locked);
            for (auto& option:options) {
                submitted.insert(std::move(option.key));
                consider(std::move(option.layout),fanout ? 0:72);
            }
        }
    }
    if (!diverse)
        for (auto& p:row_trail_candidates(cell,cfg,&budget)) consider(std::move(p));

    // Reuse the complementary component walker for two-row leaves.
    // Only feed candidate placements into the existing shared probe.
    const auto prior=pool.size();
    auto add_trails=[&](bool cross) {
        if (cell.devices.size()>80 || stopped(budget)) return;
        paired::Dual graph(cell);
        if (graph.bands[0].size()==graph.bands[1].size()) {
            auto groups=paired::components(graph);
            auto bank=paired::segment_bank(graph,groups,2,false,160,seed,budget,true,cross ? &owner:nullptr);
            for (auto& [width,options]:bank) {
                if (width>bank.begin()->first+3 || stopped(budget)) break;
                size_t tries=0;
                for (const auto& [score,cover]:options) {
                    if (tries++>=6 || stopped(budget)) break;
                    Placement p{{},{},0};
                    paired::measure(graph,cover,24,&p);
                    p.reported_width=p.width+1;
                    p.from_row_trails=true;
                    consider(std::move(p));
                }
            }
        }
    };
    add_trails(false);
    if (pool.size()>prior) {
        std::stable_sort(pool.begin()+prior,pool.end());
        search_log("asym-pool size=",cell.devices.size()," added=",pool.size()-prior,
                   " prior=",prior," width=",pool[prior].p.width/2+2);
        if (pool.size()>prior+4) pool.resize(prior+4);
    }
    auto sort_pool=[&] {
        std::stable_sort(pool.begin(),pool.end());
    };
    sort_pool();
    if (pool.size()>14) pool.resize(14);
    auto assess=[&](Profile& tile,n7::RouteEffort effort,int ms) {
        if (stopped(budget)) return;
        auto until=std::min(budget.deadline,Clock::now()+std::chrono::milliseconds(ms));
        auto nets=n7::route_whole(cell,tile.p,cfg,seed,until,nullptr,nullptr,nullptr,{},nullptr,effort);
        size_t missed=nets.empty() ? cell.devices.size():std::count_if(nets.begin(),nets.end(),
                                     [](const NetRoute& n){return !n.connected;});
        if (tile.p.route_seeds && tile.missing<missed) return;
        tile.missing=missed;
        tile.p.route_seeds=std::make_shared<const std::vector<NetRoute>>(std::move(nets));
    };
    const size_t regular=pool.size();
    if (!owner.empty()) add_trails(true);
    if (pool.size()>regular) {
        std::stable_sort(pool.begin()+regular,pool.end());
        if (pool.size()>regular+4) pool.resize(regular+4);
    }
    for (auto& tile:pool) assess(tile,n7::RouteEffort::Local,160);
    if (pool.size()>regular && !stopped(budget)) {
        auto from=pool.begin()+regular;
        auto before=regular ? std::min_element(pool.begin(),from)->missing:cell.devices.size();
        auto after=std::min_element(from,pool.end());
        search_log("mix-leaf size=",cell.devices.size()," offered=",pool.size()-regular,
                   " before=",before," after=",after->missing," cpp=",after->p.width/2+2);
    }
    sort_pool();
    const size_t keep=diverse ? 4:5;
    if (pool.size()>keep) pool.resize(keep);
    int solved=0;
    for (auto& tile:pool) {
        if (!diverse || !tile.p.route_seeds || tile.missing) assess(tile,n7::RouteEffort::Screen,diverse ? 1250:650);
        if (!tile.missing) ++solved;
        if (diverse && solved>=2) break;
    }
    sort_pool();
    return pool;
}

Placement translated(const Placement& src,int width,int shift,bool mirror) {
    Placement p=src;
    p.width=width;p.reported_width=width+1;
    for (auto* side:{&p.n,&p.p}) {
        for (auto& d:*side) {
            if (mirror) {d.x=src.width-2-d.x;d.flipped=!d.flipped;}
            d.x+=shift;
        }
        if (mirror) std::sort(side->begin(),side->end(),[](const auto& a,const auto& b){
            return std::tie(a.row,a.x)<std::tie(b.row,b.x);
        });
    }
    return p;
}

// A pair of rows repeats the N/P orientation and track phase. Reflect
// across the active interval (including diffusion columns 0 and width).
// Only complete local trees are donors. A net spanning two tiles needs
// fresh routing, even if its two independent halves were both complete.
void append_donors(std::vector<NetRoute>& donors,const std::vector<NetRoute>& src,
                   int width,int shift,bool mirror,int row,bool flip) {
    auto move=[&](Point& q) {
        q.col=shift+(mirror ? width-q.col:q.col);
        q.x=q.col*(n7::pitch/4);
        q.y=18*12*row+(flip ? 18*22-q.y:q.y);
    };
    for (const auto& tree:src) if (tree.connected) {
        auto& net=donors.emplace_back(tree);
        if (net.pin.z>=0) move(net.pin);
        for (auto& t:net.terminals) move(t);
        for (auto& [a,b]:net.edges) {move(a);move(b);}
        for (auto& path:net.paths) for (auto& t:path) move(t);
    }
}

struct Choice {
    std::vector<size_t> pick;
    int cost=0;
};

int interaction(const Profile& a,const Profile& b,int distance) {
    int cost=0;
    for (const auto& [net,span]:a.spans) {
        auto it=b.spans.find(net);
        if (it==b.spans.end()) continue;
        auto [lo,hi]=it->second;
        cost+=std::max({0,lo-span.second,span.first-hi})*(distance==1 ? 8:3);
    }
    return cost;
}

// Join two independent two-row problems at a legal diffusion break.
// A full pair of empty sites costs the same as the two original edge
// allowances. Rebuild contacts on the composite, not on either half.
std::vector<Profile> beside(const std::vector<Profile>& left,const std::vector<Profile>& right,
                            const PlacementFeedback& budget) {
    std::vector<Profile> result;
    for (const auto& a:left) for (const auto& b:right) {
        if (stopped(budget)) return {};
        const int offset=a.p.width+4, width=offset+b.p.width;
        const auto missing=a.missing+b.missing;
        if (missing>left.front().missing+right.front().missing+1) continue;
        for (bool ma:{false,true}) for (bool mb:{false,true}) for (bool flip:{false,true}) {
            auto p=translated(a.p,width,0,ma);
            auto q=translated(b.p,width,offset,mb);
            for (const auto* side:{&q.n,&q.p}) for (auto d:*side) {
                if (flip) d.row^=1;
                (d.fet.pmos ? p.p:p.n).push_back(std::move(d));
            }
            for (auto* side:{&p.n,&p.p}) std::stable_sort(side->begin(),side->end(),
                [](const auto& x,const auto& y){return x.row<y.row;});
            if (!printable(p)) continue;
            auto donors=std::make_shared<std::vector<NetRoute>>();
            if (a.p.route_seeds) append_donors(*donors,*a.p.route_seeds,a.p.width,0,ma,0,false);
            if (b.p.route_seeds) append_donors(*donors,*b.p.route_seeds,b.p.width,offset,mb,0,flip);
            p.route_seeds=std::move(donors);
            auto& entry=result.emplace_back(profile(std::move(p)));
            entry.missing=missing;
            entry.cost+=a.cost+b.cost;
        }
    }
    std::stable_sort(result.begin(),result.end());
    if (result.size()>32) result.resize(32);
    return result;
}


bool combine(const Cell& cell,const Config& cfg,const PlacementFeedback& budget,const Publish& publish,
             const std::vector<std::vector<Profile>>& source,int width,
             std::vector<std::vector<Placement>>& deferred,bool grid,bool narrow=false) {
    std::vector<std::vector<Profile>> rows(source.size());
    for (size_t i=0;i<rows.size();++i) {
        auto& options=rows[i];
        for (const auto& base:source[i]) {
            if (stopped(budget)) return false;
            const int slack=width-base.p.width;
            for (int shift=0;shift<=slack;shift+=2) {
                for (bool mirror:{false,true}) for (bool flip:{false,true}) {
                    if (flip && source.size()==2 && !grid) continue;
                    auto result=profile(translated(base.p,width,shift,mirror));
                    if (!printable(result.p)) continue;
                    if (flip) {
                        for (auto* ds:{&result.p.p,&result.p.n}) {
                            for (auto& d:*ds) d.row^=1;
                            std::stable_sort(ds->begin(),ds->end(),[](auto& a,auto& b){return a.row<b.row;});
                        }
                    }
                    result.cost=base.cost+10000*int(base.missing);
                    if (base.p.route_seeds) {
                        auto trees=std::make_shared<std::vector<NetRoute>>();
                        append_donors(*trees,*base.p.route_seeds,base.p.width,shift,mirror,int(2*i),flip);
                        result.p.route_seeds=std::move(trees);
                    }
                    options.push_back(std::move(result));
                }
            }
            if (options.size()>=60) break;
        }
        if (options.empty()) {
            search_log("partition-screen cpp=",width/2+2," empty_pair=",i," narrow=",narrow);
            return false;
        }
    }
    std::vector<Choice> beam(1);
    for (size_t i=0;i<rows.size();++i) {
        std::vector<Choice> next;
        for (const auto& prefix:beam) {
            if (stopped(budget)) return false;
            for (size_t j=0;j<rows[i].size();++j) {
                auto& candidate=next.emplace_back(prefix);
                candidate.pick.push_back(j);
                candidate.cost+=rows[i][j].cost;
                for (size_t k=0;k<i;++k)
                    candidate.cost+=interaction(rows[k][prefix.pick[k]],rows[i][j],i-k);
            }
        }
        const auto keep=std::min<size_t>(next.size(),256);
        std::partial_sort(next.begin(),next.begin()+keep,next.end(),[](const auto& a,const auto& b){
            return std::tie(a.cost,a.pick)<std::tie(b.cost,b.pick);
        });
        next.resize(keep);
        beam=std::move(next);
    }
    std::multimap<int,Placement> candidates;
    size_t double_mp=0,access=0,cut=0;
    for (const auto& choice:beam) {
        if (stopped(budget)) return false;
        Placement p{{},{},width};
        p.packed_rows=true;p.reported_width=width+1;
        auto donors=std::make_shared<std::vector<NetRoute>>();
        for (size_t i=0;i<rows.size();++i) {
            const auto& row=rows[i][choice.pick[i]].p;
            if (row.route_seeds) donors->insert(donors->end(),row.route_seeds->begin(),row.route_seeds->end());
            for (const auto* band:{&row.n,&row.p}) for (auto d:*band) {
                d.row+=2*i;
                (d.fet.pmos ? p.p:p.n).push_back(std::move(d));
            }
        }
        bool rejected=false;std::string evidence;
        auto test=p;
        test.plan_contacts=test.extend_pode=true;
        auto inputs=n7::prepare_row_route(cell,test,cfg,rejected);
        if (!inputs) {++(rejected ? double_mp:access);continue;}
        if (n7::compulsory_cut_failure(*inputs,evidence)) {++cut;continue;}
        auto changed=n7::repair_demand(*inputs,*donors);
        p.route_seeds=std::move(donors);
        candidates.emplace(choice.cost+n7::contact_demand(*inputs)+changed.second*1000,std::move(p));
    }
    // A shift can change the available PO/MD contacts or the snapped
    // positions of vias. Rank the shortlist by what actually survives
    // destination-grid replay before spending time on a full reroute.
    std::multimap<int,Placement> ranked;
    for (auto& [cost,p]:candidates) {
        if (stopped(budget)) return false;
        if (ranked.size()>=20) break;
        auto test=p;
        test.plan_contacts=test.extend_pode=true;
        RouteConflict conflict;
        n7::route_whole(cell,test,cfg,0,budget.deadline,nullptr,nullptr,nullptr,{},nullptr,
            n7::RouteEffort::Replay,nullptr,&conflict,p.route_seeds.get());
        ranked.emplace(cost-2000*int(conflict.inherited),std::move(p));
    }
    // Share the first pass across stack orders. Hundreds of nearly
    // identical rotations must not starve a slightly wider contour.
    const size_t quota=narrow ? 2:std::max<size_t>(1,12/source.size());
    std::vector<Placement> batch,later;
    for (auto& entry:ranked) {
        if (batch.size()+later.size()>=12) break;
        (batch.size()<quota ? batch:later).push_back(std::move(entry.second));
    }
    if (!later.empty() && !narrow) deferred.push_back(std::move(later));
    search_log("partition-screen cpp=",width/2+2," beam=",beam.size()," preflight=",candidates.size(),
               " double_mp=",double_mp," access=",access," cut=",cut,
               " replayed=",ranked.size()," published=",batch.size()," narrow=",narrow);
    if (!batch.empty()) {
        search_log("partition-tiles cpp=",width/2+2," candidates=",batch.size());
        publish(std::move(batch));
        return true;
    }
    return false;
}
}

void partition_tiles(const Cell& cell,const Config& cfg,const PlacementFeedback& budget,const Publish& publish) {
    using namespace tiles;
    if (cfg.rows<2 || cfg.rows%2 || cfg.negotiated_routing || cfg.sat_fallback || cfg.fixed_width_nm ||
        cell.devices.size()<64 || stopped(budget)) return;
    const bool grid=cell.devices.size()>size_t(cfg.rows)*40;
    // Split wide bands horizontally until each leaf fits the ordinary
    // two-row solver. The inverse joins below preserve sibling order.
    const bool hierarchical=grid && cfg.rows>4;
    if (grid && !hierarchical && cell.devices.size()>size_t(cfg.rows)*80) return;
    if (hierarchical && cell.devices.size()>size_t(cfg.rows)*160) return;
    unsigned seed=1;
    if (const char* env=std::getenv("STDGEN_SEED")) seed=std::stoul(env);
    auto parts=cfg.rows>=4 ? fusion_tiles(cell,cfg.rows/2,seed,budget) : std::vector<Cell>{};
    if (cfg.rows>=4 && (parts.empty() || cfg.rows>4)) {
        auto cones=cone_tiles(cell,cfg.rows/2,seed,budget);
        if (cones.size()==size_t(3*cfg.rows/2)) cones.clear();
        // Preserve an already balanced repeated cone cover. A different
        // source hierarchy need not produce the same column symmetries.
        if (!cones.empty() && cones.size()==parts.size()) {
            auto bounds=std::minmax_element(cones.begin(),cones.end(),[](const auto& a,const auto& b) {
                return a.devices.size()<b.devices.size();
            });
            if (5*bounds.second->devices.size()<=6*bounds.first->devices.size()) {
                search_log("fusion-tiles preserving balanced cone cover");
                parts.clear();
            }
        }
        if (parts.empty()) parts=std::move(cones);
    }
    const bool cones=!parts.empty();
    if (!cones) parts=split_tile_cells(cell,grid && !hierarchical ? cfg.rows:cfg.rows/2,seed,budget,hierarchical);
    int levels=0;
    if (cones) for (size_t bands=cfg.rows/2;bands<parts.size();bands*=2) ++levels;
    while (!cones && hierarchical && !parts.empty() && parts.size()<size_t(cfg.rows)*2 &&
           std::any_of(parts.begin(),parts.end(),[](const auto& part){return part.devices.size()>80;})) {
        std::vector<Cell> next;
        for (auto& part:parts) {
            auto children=split_tile_cells(part,2,seed+unsigned(next.size()),budget,true);
            if (children.size()!=2) return;
            for (auto& child:children) next.push_back(std::move(child));
        }
        parts=std::move(next);
        ++levels;
    }
    if (hierarchical) search_log("hierarchy bands=",cfg.rows/2," levels=",levels," leaves=",parts.size());
    // Parallel fingers create ties in the local traversal and favor
    // splitting a diffusion component during unrestricted row moves.
    std::set<std::tuple<bool,std::string,std::string,std::string>> edges;
    bool parallel=false;
    for (const auto& f:cell.devices) if (f.source!=f.drain) {
        auto [a,b]=std::minmax(f.source,f.drain);
        if (!edges.emplace(f.pmos,f.gate,a,b).second) {parallel=true;break;}
    }
    std::mt19937 rng(seed);
    if (!cones && parallel) for (auto& part:parts) std::shuffle(part.devices.begin(),part.devices.end(),rng);
    if (parts.empty()) return;
    std::vector<std::vector<Profile>> pool;
    std::vector<std::future<std::vector<Profile>>> workers;
    std::map<std::string,size_t> owner;
    for (size_t i=0;i<cell.instances.size();++i)
        for (size_t d:cell.instances[i]) owner.emplace(cell.devices.at(d).name,i);
    const unsigned attempts=cones ? 9u:hierarchical ? 4u:parts.size()>2 ? 10u:3u;
    for (const auto& part:parts) {
        if (stopped(budget) || part.devices.size()>80) return;
        workers.emplace_back(std::async(std::launch::async,[&,c=&part]{
            std::vector<Profile> candidates;
            for (unsigned it=0;it<attempts && !stopped(budget);++it) {
                auto local=*c;
                const unsigned start=seed+it*10+(cones ? unsigned(c-parts.data())*197:0);
                if (cones && it) {
                    std::mt19937 random(start);
                    std::shuffle(local.devices.begin(),local.devices.end(),random);
                }
                auto batch=tile_pool(local,cfg,budget,start,parts.size()>2 || it>0,cones || parallel || it+1==attempts,owner);
                candidates.insert(candidates.end(),std::make_move_iterator(batch.begin()),std::make_move_iterator(batch.end()));
                std::stable_sort(candidates.begin(),candidates.end());
                if (parts.size()>2) retain_frontier(candidates);
                else if (candidates.size()>10) candidates.resize(10);
                if (!candidates.empty() && !candidates.front().missing) break;
            }
            return candidates;
        }));
    }
    for (const auto& part:parts) {
        if (stopped(budget)) return;
        auto candidates=workers[pool.size()].get();
        auto& row=pool.emplace_back(std::move(candidates));
        if (row.empty()) return;
        auto min=std::min_element(row.begin(),row.end(),[](const auto& a,const auto& b){return a.p.width<b.p.width;});
        search_log("partition-pair n=",part.devices.size()," shapes=",row.size()," min_cpp=",min->p.width/2+2,
                   " best_cpp=",row.front().p.width/2+2," missing=",row.front().missing);
    }
    if (cones) {
        auto original=pool;
        for (size_t i=0;i<pool.size();++i) {
            auto& row=pool[i];
            for (size_t j=0;j<original.size();++j) if (j!=i) {
                for (const auto& source:original[j]) if (!source.missing) {
                    auto placed=clone_tile(parts[j],source.p,parts[i]);
                    if (!placed) break;
                    auto tile=profile(std::move(*placed));
                    tile.cost=source.cost;
                    row.push_back(std::move(tile));
                }
            }
            std::stable_sort(row.begin(),row.end(),[](const auto& a,const auto& b) {
                return std::tie(a.missing,a.p.width,a.cost)<std::tie(b.missing,b.p.width,b.cost);
            });
            retain_frontier(row);
            search_log("cone-shared n=",parts[i].devices.size()," shapes=",row.size()," cpp=",row.front().p.width/2+2," missing=",row.front().missing);
        }
    }
    // A wide grid may have a small separator between columns. Keep each
    // column's real multi-row forest through the horizontal joins.
    if (cones && pool.size()>size_t(cfg.rows/2) && cfg.rows>=4)
        grow_columns(cell,cfg,parts,pool,budget,publish,seed);
    // Three columns are assembled by grow_columns. Binary reduction
    // would pair the last leaf of one band with the next band.
    if (cones && parts.size()==size_t(3*cfg.rows/2)) return;
    while (levels>0) {
        std::vector<std::vector<Profile>> parents;
        for (size_t i=0;i<pool.size();i+=2) {
            auto joined=beside(pool[i],pool[i+1],budget);
            if (joined.empty()) return;
            retain_frontier(joined);
            search_log("hierarchy join level=",levels," cpp=",joined.front().p.width/2+2,
                       " missing=",joined.front().missing);
            parents.push_back(std::move(joined));
        }
        pool=std::move(parents);
        --levels;
    }
    if (!cones && grid && !hierarchical) {
        // A pair of unsolved halves already consumes the entire M2
        // escalation threshold before the crossing net is added.
        if (cfg.rows==2 && cfg.max_metal_layer==2 &&
            std::all_of(pool.begin(),pool.end(),[](const auto& row){return row.front().missing!=0;})) {
            search_log("partition-band deferred: no closed half on M2");
            return;
        }
        std::stable_sort(pool.begin(),pool.end(),[](const auto& a,const auto& b){
            return a.front().p.width<b.front().p.width;
        });
        std::vector<std::vector<Profile>> pairs;
        for (size_t i=0;i<pool.size()/2;++i) {
            auto pair=beside(pool[i],pool[pool.size()-1-i],budget);
            if (pair.empty()) return;
            search_log("partition-band shapes=",pair.size()," cpp=",pair.front().p.width/2+2);
            pairs.push_back(std::move(pair));
        }
        pool=std::move(pairs);
    }
    int minimum=0,narrowest=0;
    for (const auto& row:pool) {
        auto min=std::min_element(row.begin(),row.end(),[](const auto& a,const auto& b){return a.p.width<b.p.width;});
        narrowest=std::max(narrowest,min->p.width);
        minimum=std::max(minimum,pool.size()>2 || grid ? row.front().p.width:min->p.width);
    }

    if (cones && pool.size()>1) {
        // Probe the extra width suggested by the largest concurrent
        // interface. One M1 track covers one through net at one site.
        const size_t columns=parts.size()/pool.size();
        std::map<std::string,std::pair<size_t,size_t>> spans;
        for (size_t i=0;i<parts.size();++i) for (const auto& n:parts[i].pins)
            spans.try_emplace(n,i/columns,i/columns).first->second.second=i/columns;
        int peak=0;
        for (size_t seam=1;seam<pool.size();++seam) {
            int demand=0;
            for (const auto& edge:spans)
                demand+=edge.second.first<seam && seam<=edge.second.second;
            peak=std::max(peak,demand);
        }
        search_log("interface-width min=",minimum/2+2," demand=",peak);
        std::set<int> used;
        const auto extra=pool.size()>4 ? std::vector<int>{2*peak,2*peak+4,2*peak-2,2*peak-4,8,0,4,2,-2,6}
                                       : std::vector<int>{0,4,8,2,-2,6,2*peak};
        for (int dx:extra) {
            if (!used.insert(dx).second) continue;
            if (stopped(budget)) return;
            if (minimum+dx>=narrowest)
                grow_stack(cell,cfg,parts,pool,budget,publish,minimum+dx,seed++);
        }
    }
    // Rotate the stack to change the pair exposed at each rail. Include
    // extra space for lateral shifts without removing narrower candidates
    // from the independent whole-cell search.
    std::vector<std::vector<Placement>> deferred;
    const size_t orders=pool.size()>2 ? pool.size():1;
    for (int width=narrowest;width<minimum && !stopped(budget);width+=2) {
        // Probe a second boundary if the first stack was rejected before
        // routing. Keep the original launch order for the wider pass.
        if (!combine(cell,cfg,budget,publish,pool,width,deferred,grid,true) && orders>1 && !stopped(budget)) {
            std::rotate(pool.begin(),pool.end()-1,pool.end());
            combine(cell,cfg,budget,publish,pool,width,deferred,grid,true);
            std::rotate(pool.begin(),pool.begin()+1,pool.end());
        }
    }
    for (int extra=0;extra<=12 && !stopped(budget);extra+=2) {
        for (size_t i=0;i<orders && !stopped(budget);++i) {
            if (orders>1) std::rotate(pool.begin(),pool.end()-1,pool.end());
            combine(cell,cfg,budget,publish,pool,minimum+extra,deferred,grid);
        }
    }
    for (auto& batch:deferred) {
        if (stopped(budget)) break;
        publish(std::move(batch));
    }
}
}
