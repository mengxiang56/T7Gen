#include "placement/tile_frontier.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include "search_log.hpp"
#include "placement/cone_tiles.hpp"
#include <algorithm>
#include <numeric>
#include <array>
#include <future>
#include <random>
#include <string_view>

namespace stdgen::placement::tiles {
using Clock=Config::Clock;
// At each physical seam, preserve a small frontier of *routed* partial
// stacks. A net is an interface pin exactly while its other users lie
// outside the prefix or it belongs to the cell interface.
Cell stack_cell(const Cell& cell,const std::vector<Cell>& parts,size_t count) {
    Cell active{cell.name,{},{}};
    std::set<std::string> outside(cell.pins.begin(),cell.pins.end()),used;
    for (size_t i=0;i<parts.size();++i) {
        if (i<count) {
            active.devices.insert(active.devices.end(),parts[i].devices.begin(),parts[i].devices.end());
            used.insert(parts[i].pins.begin(),parts[i].pins.end());
        } else outside.insert(parts[i].pins.begin(),parts[i].pins.end());
    }
    for (const auto& n:used) if (outside.count(n)) active.pins.push_back(n);
    return active;
}

// Boundary contacts need a full uninterrupted M1 corridor. The nearest
// M1 site from each side determines the line-end clearance on a column.
// Repeated views retain their routes, so the names need no copies here.
struct StripFront {
    struct Tip { std::string_view net; int track; };
    std::map<int,Tip> closest;
    std::map<std::string_view,std::vector<int>> open;
    explicit StripFront(const Placement& placement,bool below) {
        if (!placement.route_seeds) return;
        for (const auto& route:*placement.route_seeds) if (route.connected) {
            for (const auto& [a,b]:route.edges) for (auto p:{a,b}) if (p.z==3) {
                const int track=p.y/18;
                auto [it,fresh]=closest.try_emplace(p.col,Tip{route.name,track});
                if (!fresh && (below ? it->second.track<track:it->second.track>track))
                    it->second={route.name,track};
            }
        }
        for (auto [col,tip]:closest) open[tip.net].push_back(col);
    }
};
int strip_cost(const StripFront& a,const StripFront& b) {
    int score=0;
    for (const auto& [col,lower]:a.closest) {
        auto it=b.closest.find(col);
        if (it==b.closest.end()) continue;
        const auto& upper=it->second;
        if (lower.net==upper.net) continue;
        if (n7::y(upper.track)-n7::y(lower.track)<440) score+=84;
    }
    for (const auto& [name,lower]:a.open) {
        auto it=b.open.find(name);
        if (it==b.open.end()) continue;
        int shift=std::numeric_limits<int>::max();
        for (int i:lower) for (int j:it->second) shift=std::min(shift,std::abs(i-j));
        score+=shift ? std::min(40,shift*2):-92;
    }
    return score;
}

static bool order_forest(const Profile& a,const Profile& b) {
    return std::tie(a.missing,a.p.width,a.cost)<std::tie(b.missing,b.p.width,b.cost);
}

// A cheap probe uses the existing trees plus one insertion pass. Spend the
// slower exchange search only on the most promising unresolved assemblies.
static void repair_frontier(const Cell& active,const Config& local,std::vector<Profile>& beam,
                            const PlacementFeedback& budget,unsigned& seed) {
    if (beam.empty() || beam.front().missing==0) return;
    std::vector<std::future<void>> tasks;
    for (auto& item:beam) {
        if (tasks.size()>=6 || stopped(budget)) break;
        tasks.push_back(std::async(std::launch::async,[&,candidate=&item,start=seed++](){
            auto& p=candidate->p;
            auto end=std::min(budget.deadline,Clock::now()+std::chrono::milliseconds(1400+int(active.devices.size())*3));
            auto routes=n7::route_whole(active,p,local,start,end,nullptr,nullptr,nullptr,{},nullptr,
                                          n7::RouteEffort::Assemble,nullptr,nullptr,p.route_seeds.get());
            if (routes.empty()) return;
            auto missed=size_t(std::count_if(routes.begin(),routes.end(),[](auto& r){return !r.connected;}));
            if (missed<candidate->missing) {
                p.route_seeds=std::make_shared<const std::vector<NetRoute>>(std::move(routes));
                candidate->missing=missed;
            }
        }));
    }
    for (auto& t:tasks) t.get();
    std::stable_sort(beam.begin(),beam.end(),order_forest);
}

void grow_stack(const Cell& cell,const Config& cfg,const std::vector<Cell>& parts,
                const Frontier& pool,const PlacementFeedback& budget,
                const Publish& publish,int width,unsigned seed) {
    std::mt19937 rng(seed);
    const int n=int(pool.size()),columns=int(parts.size())/n;
    // A single seam has no intermediate prefix. In that case keep the
    // compact placement order and let actual routing rank the joints.
    const bool lookahead=n>2;
    // As the number of seams grows, errors in the prefix accumulate.
    // Revisit incomplete trees at every step of a deep stack. For shallow
    // stacks, sample more distinct placements before committing to a repair.
    const bool broad=n<=4 && width<=160;
    std::vector<Profile> beam;
    for (int i=0;i<n && !stopped(budget);++i) {
        auto active=i+1==n ? cell : stack_cell(cell,parts,(i+1)*columns);
        Config local=cfg;
        local.rows=2*(i+1);
        std::vector<Profile> options;
        for (const auto& base:pool[i]) {
            int slack=width-base.p.width;
            for (int dx=0;dx<=slack;dx+=2) for (int m:{0,1}) for (int f:{0,1}) {
                if (stopped(budget)) return;
                auto p=translated(base.p,width,dx,m);
                if (!printable(p)) continue;
                if (f) for (auto* band:{&p.n,&p.p}) {
                    for (auto& d:*band) d.row^=1;
                    std::stable_sort(band->begin(),band->end(),[](auto& a,auto& b){return a.row<b.row;});
                }
                auto trees=std::make_shared<std::vector<NetRoute>>();
                if (base.p.route_seeds) append_donors(*trees,*base.p.route_seeds,base.p.width,dx,m,2*i,f);
                p.route_seeds=std::move(trees);
                auto& q=options.emplace_back(profile(std::move(p)));
                q.missing=base.missing;
                q.cost=base.cost;
            }
        }
        if (options.empty()) return;
        if (!i) {
            if (lookahead) std::shuffle(options.begin(),options.end(),rng);
            if (lookahead) std::stable_sort(options.begin(),options.end(),[](const auto& a,const auto& b){return a.missing<b.missing;});
            for (auto& p:options) {
                beam.push_back(std::move(p));
                if (beam.size()==size_t(lookahead?24:64)) break;
            }
            continue;
        }
        struct Entry {
            int score;
            size_t before,add;
        };
        std::vector<Entry> candidates;
        std::vector<StripFront> bottoms,tops;
        for (const auto& base:beam) bottoms.emplace_back(base.p,true);
        for (const auto& tail:options) tops.emplace_back(tail.p,false);
        for (size_t j=0;j<beam.size();++j) for (size_t k=0;k<options.size();++k) {
            auto& a=beam[j];
            auto& b=options[k];
            int cost=200*int(a.missing+b.missing)+interaction(a,b,1)+int(rng()%120)
                      +strip_cost(bottoms[j],tops[k]);
            candidates.push_back({cost,j,k});
        }
        std::stable_sort(candidates.begin(),candidates.end(),[](auto& a,auto& b){return a.score<b.score;});
        struct Probe {
            Placement p;
            std::shared_ptr<const n7::RowRouteInputs> inputs;
        };
        std::multimap<int,Probe> top;
        size_t sampled=0;
        for (const auto& c:candidates) {
            if (stopped(budget)) return;
            if (sampled++>=(broad?1800u:600u) || top.size()>=(broad?240u:72u)) break;
            auto p=beam[c.before].p;
            const auto& tail=options[c.add].p;
            p.plan_contacts=p.extend_pode=p.packed_rows=true;
            for (auto* band:{&tail.n,&tail.p}) for (auto d:*band) {
                d.row+=2*i;
                (d.fet.pmos ? p.p:p.n).push_back(std::move(d));
            }
            bool rejected=false;
            std::string reason;
            auto in=n7::prepare_row_route(active,p,local,rejected);
            if (!in || n7::gate_landing_failure(*in,reason) || n7::compulsory_cut_failure(*in,reason)) continue;
            auto donors=std::make_shared<std::vector<NetRoute>>(*p.route_seeds);
            donors->insert(donors->end(),tail.route_seeds->begin(),tail.route_seeds->end());
            p.route_seeds=donors;
            auto demand=n7::repair_demand(*in,*donors);
            top.emplace(c.score+75*demand.second+n7::contact_demand(*in),Probe{std::move(p),in});
        }
        if (top.empty()) {
            search_log("stack-blocked rows=",local.rows," width=",width/2+2," sampled=",sampled);
            return;
        }
        std::vector<std::future<Profile>> tests;
        beam.clear();
        for (auto& [cost,probe]:top) {
            if (stopped(budget)) return;
            auto test=[&,probe=std::move(probe),start=unsigned(rng())]() mutable {
                auto& p=probe.p;
                auto deadline=std::min(budget.deadline,Clock::now()+std::chrono::milliseconds(
                    broad ? 180+int(active.devices.size()) : (i+1==n?800:160)+2*int(active.devices.size())));
                auto routes=n7::route_whole(active,p,local,start,deadline,nullptr,nullptr,nullptr,
                                probe.inputs,nullptr,broad ? n7::RouteEffort::Connect:n7::RouteEffort::Assemble,nullptr,nullptr,p.route_seeds.get());
                size_t missed=routes.empty() ? active.devices.size():size_t(std::count_if(routes.begin(),routes.end(),
                    [](const auto& r){return !r.connected;}));
                if (!routes.empty()) p.route_seeds=std::make_shared<const std::vector<NetRoute>>(std::move(routes));
                auto out=profile(std::move(p));
                out.missing=missed;
                return out;
            };
            tests.emplace_back(std::async(std::launch::async,std::move(test)));
            if (tests.size()==6) {
                for (auto& t:tests) beam.push_back(t.get());
                tests.clear();
                if (!broad && beam.size()>=18) break;
                if (beam.size()>=60 && std::count_if(beam.begin(),beam.end(),[](const auto& p){return p.missing==0;})>=6) break;
            }
        }
        for (auto& t:tests) beam.push_back(t.get());
        const size_t probed=beam.size();
        std::stable_sort(beam.begin(),beam.end(),order_forest);
        if (beam.size()>24) beam.resize(24);
        if (broad && lookahead) repair_frontier(active,local,beam,budget,seed);
        search_log("stack-growth rows=",local.rows," width=",width/2+2," probed=",probed,
                   " preflight=",top.size()," jobs=",beam.front().p.route_seeds->size()," missing=",beam.front().missing);
        const size_t limit=broad ? 12:6;
        if (beam.size()>limit) beam.resize(limit);
    }
    if (!stopped(budget) && !beam.empty()) {
        std::vector<Placement> out;
        for (auto& entry:beam) {
            out.push_back(std::move(entry.p));
            if (out.size()==size_t(lookahead?2:4)) break;
        }
        publish(std::move(out));
    }
}


// A short join needs compatible diffusion ends on both polarities of
// every row. A larger gap may retain the normal break between devices.
bool shared_seam(const Placement& p,int offset) {
    for (auto* band:{&p.n,&p.p}) for (size_t k=1;k<band->size();++k) {
        const auto& before=(*band)[k-1];
        const auto& after=(*band)[k];
        if (before.row!=after.row || before.x>=offset || after.x<offset) continue;
        const int delta=after.x-before.x;
        if (delta>=6) continue;
        const auto& left=before.flipped ? before.fet.drain:before.fet.source;
        const auto& right=after.flipped ? after.fet.source:after.fet.drain;
        if (delta!=2 || left!=right) return false;
    }
    return true;
}

// A band's bounding box includes the slack of its shorter rows. When
// boxes overlap, the boundary position is different in every row.
// Check the actual end devices before combining the two ordered lists.
bool contour_seam(const Placement& a,const Placement& b,int rows,bool flip) {
    auto compatible=[&](const auto& left,const auto& right) {
        for (int row=0;row<rows;++row) {
            const Placed *last=nullptr,*first=nullptr;
            for (const auto& t:left) if (t.row==row && (!last || last->x<t.x)) last=&t;
            for (const auto& t:right) if ((flip ? rows-1-t.row:t.row)==row && (!first || first->x>t.x)) first=&t;
            if (!last || !first || first->x-last->x>=6) continue;
            if (first->x-last->x!=2) return false;
            const auto& source=last->flipped ? last->fet.drain:last->fet.source;
            const auto& drain=first->flipped ? first->fet.source:first->fet.drain;
            if (source!=drain) return false;
        }
        return true;
    };
    return compatible(a.n,b.n) && compatible(a.p,b.p);
}

// Price attachment regions of the same signal on opposite sides. A
// through M2 track needs no new cuts. Actual routing still checks space.
static int trunk_cost(const std::vector<NetRoute>& trees,size_t left_count) {
    int burden=0;
    std::map<std::string,std::array<std::vector<Point>,2>> regions;
    for (size_t j=0;j<trees.size();++j) {
        const auto& t=trees[j];
        if (t.pin.z!=3) continue;
        auto& region=regions[t.name][j>=left_count];
        for (const auto& [u,v]:t.edges) for (const auto& z:{u,v})
            if (z.z==3 || z.z==5) region.push_back(z);
    }
    for (const auto& [pin,sides]:regions) if (!sides[0].empty() && !sides[1].empty()) {
        int distance=std::numeric_limits<int>::max();
        for (auto u:sides[0]) for (auto v:sides[1]) {
            int dx=std::abs(u.col-v.col),dy=std::abs(u.y-v.y)/18;
            int vias=int(u.z==3)+int(v.z==3);
            int price=dx+dy*3+vias*5;
            if (dy==0 && !vias) price-=22;
            distance=std::min(distance,price);
        }
        burden+=distance;
    }
    return burden;
}

// A deep pair can expose the same local circuit in a different band
// order. Prune on device prefixes and require the complete external-net
// bijection before moving either the bands or any of their routed trees.
bool align_pair(const Cell& cell,std::vector<Cell>& ordered,std::vector<size_t>& index,
                const PlacementFeedback& budget) {
    if (ordered.empty() || ordered.size()%2 || stopped(budget)) return false;
    const size_t bands=ordered.size()/2;
    index.resize(bands);
    std::iota(index.begin(),index.end(),0);
    auto left=stack_cell(cell,ordered,bands);
    auto swapped=ordered;
    std::rotate(swapped.begin(),swapped.begin()+bands,swapped.end());
    auto right=stack_cell(cell,swapped,bands);
    if (left.devices.size()!=right.devices.size() || left.pins.size()!=right.pins.size()) return false;
    size_t visits=0;
    auto search=[&](auto& self,size_t depth,const Cell& prefix)->bool {
        if (++visits>1024 || stopped(budget)) return false;
        if (depth==bands) return bool(clone_tile(left,Placement{},prefix));
        for (size_t k=depth;k<bands;++k) {
            const auto& group=swapped[index[k]].devices;
            auto next=prefix;
            next.devices.insert(next.devices.end(),group.begin(),group.end());
            Cell a{left.name,{},{}},b{right.name,{},{}};
            a.devices.assign(left.devices.begin(),left.devices.begin()+next.devices.size());
            b.devices=next.devices;
            if (!clone_tile(a,Placement{},b)) continue;
            std::swap(index[depth],index[k]);
            if (self(self,depth+1,next)) return true;
            std::swap(index[depth],index[k]);
        }
        return false;
    };
    right.devices.clear();
    if (!search(search,0,right)) return false;
    for (size_t r=0;r<bands;++r) ordered[bands+r]=std::move(swapped[index[r]]);
    return true;
}

void grow_columns(const Cell& cell,const Config& cfg,const std::vector<Cell>& parts,
                  const Frontier& pool,const PlacementFeedback& budget,
                  const Publish& publish,unsigned seed) {
    const size_t bands=cfg.rows/2,n=parts.size()/bands;
    std::vector<Cell> ordered;
    for (size_t c=0;c<n;++c) for (size_t r=0;r<bands;++r) ordered.push_back(parts[r*n+c]);
    std::vector<std::vector<Profile>> previous(n);
    std::vector<size_t> index;
    const bool repeated=bands>4 && n==2 && align_pair(cell,ordered,index,budget);
    auto solve=[&](size_t c,unsigned& start) {
        if (stopped(budget)) return;
        std::vector<std::vector<Profile>> leaves;
        std::vector<Cell> selected=ordered;
        std::rotate(selected.begin(),selected.begin()+c*bands,selected.end());
        auto part=stack_cell(cell,selected,bands);
        selected.resize(bands);
        int minimum=0;
        for (size_t r=0;r<bands;++r) {
            leaves.push_back(pool[(repeated && c ? index[r]:r)*n+c]);
            minimum=std::max(minimum,leaves.back().front().p.width);
        }
        auto& frontier=previous[c];
        auto receive=[&](std::vector<Placement> layouts) {
            for (auto& p:layouts) {
                auto candidate=profile(std::move(p));
                auto& routes=*candidate.p.route_seeds;
                candidate.missing=std::count_if(routes.begin(),routes.end(),[](auto& t){return !t.connected;});
                frontier.push_back(std::move(candidate));
            }
        };
        const auto widths=repeated ? std::vector<int>{10,14,8,12,18,6} :
            bands<4 ? std::vector<int>{0,2,4,6,8}:std::vector<int>{4,8,0,6,12,2};
        for (int dx:widths) {
            if (stopped(budget)) return;
            grow_stack(part,cfg,selected,leaves,budget,receive,minimum+dx,start++);
            std::stable_sort(frontier.begin(),frontier.end(),order_forest);
            if (bands==2) repair_frontier(part,cfg,frontier,budget,start);
            if (repeated ? !frontier.empty() && !frontier.front().missing :
                frontier.size()>=(bands<4?8u:4u) && !frontier[1].missing) break;
        }
        if (frontier.empty()) return;
        if (repeated) repair_frontier(part,cfg,frontier,budget,start);
        if (frontier.size()>16) frontier.resize(16);
        search_log("strip-solved index=",c," candidates=",frontier.size()," width=",frontier.front().p.width/2+2,
                   " missing=",frontier.front().missing);
    };
    if (repeated) {
        // Two independent starts share their complete trees. The geometric
        // checks and the final whole-cell replay remain mandatory.
        auto worker=std::async(std::launch::async,[&,start=seed+13]() mutable {solve(1,start);});
        unsigned start=seed;
        solve(0,start);
        worker.get();
        if (stopped(budget)) return;
        auto left=stack_cell(cell,ordered,bands);
        std::rotate(ordered.begin(),ordered.begin()+bands,ordered.end());
        auto right=stack_cell(cell,ordered,bands);
        const auto sizes=std::make_pair(previous[0].size(),previous[1].size());
        for (size_t i=0;i<2;++i) {
            const size_t count=i ? sizes.second:sizes.first;
            for (size_t j=0;j<count && !previous[i][j].missing;++j) {
                auto mapped=clone_tile(i ? right:left,previous[i][j].p,i ? left:right);
                if (mapped) previous[1-i].push_back(profile(std::move(*mapped)));
            }
        }
        for (auto& group:previous) std::stable_sort(group.begin(),group.end(),order_forest);
    } else {
        for (size_t c=0;c<n;++c) {
            solve(c,seed);
            if (previous[c].empty()) return;
        }
    }
    if (repeated && (previous[0].empty() || previous[1].empty())) return;
    auto beam=std::move(previous.front());
    for (size_t c=1;c<n;++c) {
        auto active=c+1==n ? cell:stack_cell(cell,ordered,(c+1)*bands);
        constexpr size_t probe_limit=504;
        std::multimap<int,Placement> options;
        auto gaps=bands<4 ? std::vector<int>{0,2,4,6}:std::vector<int>{4,6,8,10};
        if (repeated) gaps.push_back(12);
        if (!cell.instances.empty()) {
            if (bands>=4) gaps.insert(gaps.end(),{0,2});
            gaps.insert(gaps.end(),{-2,-4,-6,-8});
        }
        size_t contours=0;
        for (auto& a:beam) for (auto& b:previous[c]) {
            if (stopped(budget)) return;
            if (repeated && (a.missing>beam.front().missing || b.missing>previous[c].front().missing)) continue;
            if (a.missing>beam.front().missing+1 || b.missing>previous[c].front().missing+1) continue;
            for (int gap:gaps) for (bool l:{false,true}) for (bool r:{false,true}) for (bool flip:{false,true}) {
                if (flip && bands==2) continue;
                int offset=a.p.width+gap,width=offset+b.p.width;
                if (offset<0 || width<a.p.width) continue;
                auto p=translated(a.p,width,0,l),q=translated(b.p,width,offset,r);
                if (gap<0 && !contour_seam(p,q,cfg.rows,flip)) continue;
                for (auto* band:{&q.n,&q.p}) for (auto& d:*band) {
                    if (flip) d.row=cfg.rows-1-d.row;
                    (d.fet.pmos ? p.p:p.n).push_back(d);
                }
                for (auto* band:{&p.n,&p.p}) std::stable_sort(band->begin(),band->end(),[](auto& u,auto& v){return u.row<v.row;});
                bool ok=true;
                if (gap>=0 && gap<4 && !shared_seam(p,offset)) continue;
                for (int i=0;i<cfg.rows && ok;++i) ok=printable_row(n7::row_view(p,i));
                if (!ok) continue;
                bool reject=false;
                std::string reason;
                auto in=n7::prepare_row_route(active,p,cfg,reject);
                if (!in || n7::gate_landing_failure(*in,reason) || n7::compulsory_cut_failure(*in,reason)) continue;
                contours+=gap<0;
                auto trees=std::make_shared<std::vector<NetRoute>>();
                append_donors(*trees,*a.p.route_seeds,a.p.width,0,l,0,false);
                const auto left_count=trees->size();
                append_donors(*trees,*b.p.route_seeds,b.p.width,offset,r,flip ? cfg.rows-2:0,flip);
                p.route_seeds=trees;
                const int missing=int(a.missing+b.missing);
                // For one interface per side, exact probes compare the
                // openings directly. Long stacks also price their trunk.
                const int score=bands==2 ? 4*width+100*missing+int(l||r)*2+int(seed%19)
                    : 24*width+90*missing+trunk_cost(*trees,left_count)+int(seed%29);
                ++seed;
                options.emplace(score,std::move(p));
                if (options.size()>probe_limit) options.erase(std::prev(options.end()));
            }
        }
        if (options.empty()) return;
        search_log("contour-join count=",c+1," legal=",contours);
        std::vector<std::future<Profile>> tests;
        beam.clear();
        for (auto& [cost,p]:options) {
            if (stopped(budget)) return;
            tests.push_back(std::async(std::launch::async,[&,p=std::move(p),start=seed++]() mutable {
                auto deadline=std::min(budget.deadline,Clock::now()+std::chrono::milliseconds(repeated ? 1200+3*active.devices.size():240+active.devices.size()));
                auto routes=n7::route_whole(active,p,cfg,start,deadline,nullptr,nullptr,nullptr,{},nullptr,
                                            n7::RouteEffort::Connect,nullptr,nullptr,p.route_seeds.get());
                size_t missed=routes.empty()?active.devices.size():size_t(std::count_if(routes.begin(),routes.end(),[](auto& r){return !r.connected;}));
                if (!routes.empty()) p.route_seeds=std::make_shared<const std::vector<NetRoute>>(std::move(routes));
                auto out=profile(std::move(p));
                out.missing=missed;
                return out;
            }));
            if (tests.size()==6) {
                for (auto& worker:tests) beam.push_back(worker.get());
                tests.clear();
                if (beam.size()>=probe_limit || (beam.size()>=36 &&
                   std::count_if(beam.begin(),beam.end(),[](const auto& p){return p.missing==0;})>=3)) break;
            }
        }
        for (auto& worker:tests) beam.push_back(worker.get());
        std::stable_sort(beam.begin(),beam.end(),order_forest);
        if (beam.size()>12) beam.resize(12);
        repair_frontier(active,cfg,beam,budget,seed);
        search_log("strip-join count=",c+1," candidates=",options.size()," width=",beam.front().p.width/2+2,
                   " missing=",beam.front().missing);
    }
    std::vector<Placement> out;
    for (auto& candidate:beam) {
        out.push_back(std::move(candidate.p));
        if (out.size()==3) break;
    }
    publish(std::move(out));
}

} // namespace stdgen::placement::tiles
