#include "placement/route_feedback.hpp"
#include "search_log.hpp"
#include "routing/detail.hpp"
#include "routing/escape.hpp"
#include "routing/fitness.hpp"
#include "routing/forest_exchange.hpp"
#include "tech/tsmc7/wiring_cost.hpp"
#include "routing/release.hpp"
#include "tech/tsmc7/access.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include <algorithm>
#include <cmath>
#include <atomic>
#include <charconv>
#include <future>
#include <string_view>
#include <thread>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <limits>
#include <numeric>
#include <stdexcept>

namespace stdgen::routing_detail {

void NetOrder::apply(std::vector<size_t>& order,const Tracks& tracks,const std::vector<Job>& jobs,
                     const std::vector<size_t>& genes) const {
    if (tracks.physical_rows && tracks.static_m0_protection && scarcity) {
        std::vector<int> priority(jobs.size());
        for (auto net:order) if (!genes[net]) {
            for (const auto& group:jobs[net].contacts) {
                int free=0;
                for (Node a:group) free+=!Tracks::has(tracks.blocked,tracks.index({a.col,a.track,1}));
                priority[net]+=12/std::max(1,free);
            }
        }
        std::stable_sort(order.begin(),order.end(),[&](auto a,auto b){return priority[a]>priority[b];});
    }
    // A targeted repair gets first access to its former bottleneck.
    if (first) {
        auto target=std::find(order.begin(),order.end(),*first);
        if (target!=order.end()) std::rotate(order.begin(),target,std::next(target));
    }
}

NetOrder recovery_order(size_t slot,unsigned wave,const std::vector<size_t>& missing) {
    NetOrder order;
    order.scarcity=slot%4==0;
    if (slot%2==0 && !missing.empty()) order.first=missing[(slot/2+wave)%missing.size()];
    return order;
}

namespace {
// A donor came from a different grid. Even a rigid column shift can move
// a via to a different snapped axis, or change the inward shift of an M2
// end pad. Recheck the same-net rules normally enforced by route_tree
// before indexing any occupancy masks. inherit() checks the destination's
// fixed obstacles, other trees, cut domains and pin access afterwards.
bool donor_geometry_ok(const Tracks& grid,const NetRoute& route) {
    auto valid=[&](Point p) {
        return p.col>=0 && p.col<=grid.last && p.y>=0 && p.y%18==0 &&
               p.y/18<=grid.top && p.z>=0 && p.z<grid.levels;
    };
    if (route.pin.z>=0 && (!valid(route.pin) || route.pin.z!=3)) return false;
    std::set<Node> terminals,contacts,bars;
    for (Point p:route.terminals) {
        if (!valid(p) || p.z!=0) return false;
        terminals.insert({p.col,p.y/18,0});
    }
    std::map<Node,unsigned> cuts;
    for (auto [a,b]:route.edges) {
        if (!valid(a) || !valid(b)) return false;
        if (a.z>b.z) std::swap(a,b);
        if (a.z==b.z) {
            if (a.z%4==1) {
                if (a.y!=b.y || std::abs(a.col-b.col)!=1) return false;
            } else if (a.z%4!=3 || a.col!=b.col || std::abs(a.y-b.y)!=18) return false;
        } else {
            if (a.col!=b.col || a.y!=b.y || b.z!=a.z+1) return false;
            if (!a.z) contacts.insert({a.col,a.y/18,0});
            else {
                if (a.col%2 || (a.y/18)%2) return false;
                const bool lower=a.z%2;
                cuts[{a.col,a.y/18,lower ? b.z:a.z}]|=lower ? 1u:2u;
            }
        }
        for (auto p:{a,b}) if (p.z==5) bars.insert({p.col,p.y/18,5});
    }
    if (contacts!=terminals) return false;
    for (auto it=cuts.begin();it!=cuts.end();++it) {
        if (it->second!=3) return false; // require both adjoining metals
        for (auto prev=cuts.begin();prev!=it;++prev)
            if (prev->first.z==it->first.z &&
                grid.geometry_conflict(prev->first,it->first,n7::NetRelation::Same)) return false;
    }
    std::vector<n7::Rectangle> pads;
    for (Node n:bars)
        pads.push_back(n7::footprint(n.col,n.track,5,n7::x(grid.last)+n7::pitch,
                                     grid.physical_rows*n7::height));
    return n7::legal_m2_corners(std::move(pads));
}

// Spatial chromosomes keep one complete route per connected net. A zero gene
// denotes a failed or ripped-up route. The pool shares identical geometries.
struct RoutedNet {
    size_t net;
    NetRoute route;
    Tracks::Bits keepout;
    Tracks::Bits occupied;
    long long wire_cost;
};
struct Candidate {
    std::vector<std::size_t> genes;
    double fitness = 0;
};
struct Region {
    int x0,y0,x1,y1;
    bool hits(const NetRoute& route) const {
        for (const auto& [a,b]: route.edges)
            if (std::min(a.col,b.col)<=x1 && x0<=std::max(a.col,b.col) &&
                std::min(a.y,b.y)<=y1 && y0<=std::max(a.y,b.y)) return true;
        return false;
    }
};

unsigned route_threads(size_t slots) {
    unsigned count=std::min(4u,std::max(1u,std::thread::hardware_concurrency()));
    if (const char* env=std::getenv("STDGEN_ROUTE_THREADS")) {
        std::string_view value(env);
        auto parsed=std::from_chars(value.begin(),value.end(),count);
        if (parsed.ec!=std::errc{} || parsed.ptr!=value.end() || !count)
            throw std::invalid_argument("STDGEN_ROUTE_THREADS must be a positive integer");
    }
    return std::min<size_t>(count,slots);
}

struct SlotStats {
    unsigned joint_calls=0,joint_commits=0,joint_trials=0,held_swaps=0;
    unsigned targeted_rips=0,cut_intercepts=0,cut_rips=0,tree_retries=0;
    std::map<std::tuple<size_t,size_t,Node>,unsigned> cut_hotspots;
    void merge(const SlotStats& s) {
        joint_calls+=s.joint_calls;joint_commits+=s.joint_commits;joint_trials+=s.joint_trials;
        held_swaps+=s.held_swaps;targeted_rips+=s.targeted_rips;cut_intercepts+=s.cut_intercepts;
        cut_rips+=s.cut_rips;tree_retries+=s.tree_retries;
        for (const auto& [key,count]:s.cut_hotspots) cut_hotspots[key]+=count;
    }
};
struct Slot {
    Candidate member;
    std::vector<RoutedNet> additions;
    std::vector<size_t> hits;
    std::vector<std::tuple<size_t,size_t,Node>> contests;
    SlotStats stats;
    BranchFailures failures;
    RouteDiagnostics diagnostics;
    bool complete=false;
};

class Population : private SlotStats {
    Tracks grid;
    bool price_upper=false;
    const std::vector<Job>& jobs;
    const Population* snapshot=nullptr;
    Slot* slot_result=nullptr;
    unsigned long master_seed;
    std::minstd_rand0 rng;
    // The native worker creates a fresh minstd_rand0 for each net-order and
    // MST shuffle. Generate their seeds from a repeatable stream instead of
    // sampling worker clocks, so the printed master seed can replay a job.
    std::mt19937_64 worker_seeds;
    template<class T> void shuffle_job(std::vector<T>& items) {
        std::minstd_rand0 worker(worker_seeds());
        std::shuffle(items.begin(),items.end(),worker);
    }
    std::vector<RoutedNet> pool;
    CutRows compulsory;
    CutHistory cut_history;
    PairWindows pair_windows;
    std::vector<Tracks::Bits> compulsory_keepouts;
    // Many of a thousand candidates encounter precisely the same occupancy,
    // especially on NAND2. Cache both successes and failures of the inner search.
    std::map<std::vector<std::size_t>,std::size_t> attempts;
    using Signature = std::vector<std::array<int,6>>;
    std::vector<std::map<Signature,std::size_t>> interned;
    std::vector<std::size_t> net_ids;

    size_t inherited() const {return snapshot ? snapshot->pool.size():0;}
    const RoutedNet& entry(size_t id) const {
        if (id<=inherited()) return snapshot->pool[id-1];
        return pool[id-inherited()-1];
    }
    int roll(int inclusive_max) {
        return std::uniform_int_distribution<int>(0,inclusive_max)(rng);
    }
    double uniform() { return std::generate_canonical<double,53>(rng); }
    void occupy(Tracks& tracks,std::size_t id) const {
        if (!tracks.accept_pin_access(entry(id).route,entry(id).occupied))
            throw std::logic_error("population replay lost M1 pin access");
        tracks.reserve(entry(id).occupied,entry(id).keepout);
        tracks.contacts.record(entry(id).route);
    }
    std::pair<size_t,bool> intern(size_t net,const NetRoute& route) {
        Signature signature;
        signature.push_back({route.pin.col,route.pin.y,route.pin.z,-1,-1,-1});
        for (auto pt:route.terminals) signature.push_back({pt.col,pt.y,pt.z,-2,-2,-2});
        for (const auto& branch:route.paths) {
            signature.push_back({-1,-1,-1,-1,-1,-1});
            if (!branch.empty()) {
                const auto& first=branch.front();
                signature.push_back({first.col,first.y,first.z,-3,-3,-3});
            }
            for (std::size_t k=1;k<branch.size();++k) {
                const auto& a=branch[k-1]; const auto& b=branch[k];
                signature.push_back({a.col,a.y,a.z,b.col,b.y,b.z});
            }
        }
        if (snapshot) {
            const auto& known=snapshot->interned[net];
            auto found=known.find(signature);
            if (found!=known.end()) return {found->second,false};
        }
        auto [it,inserted]=interned[net].try_emplace(std::move(signature),inherited()+pool.size()+1);
        return {it->second,inserted};
    }
    RoutedNet describe_tree(size_t net,NetRoute route) const {
        RoutedNet entry{net,std::move(route),Tracks::Bits(grid.blocked.size()),Tracks::Bits(grid.blocked.size()),0};
        auto add_vertex=[&](Node n) {
            if (grid.physical_rows || (n.z!=2 && n.z!=4)) {
                Tracks::mark(entry.occupied,grid.index(n));
                grid.mark_keepout(entry.keepout,n);
            }
        };
        for (const auto& [p,q] : entry.route.edges) {
            Node a{p.col,p.y/18,p.z}, b{q.col,q.y/18,q.z};
            add_vertex(a); add_vertex(b);
            if (a.z==b.z) entry.wire_cost+=distance(a,b);
            else if (a.z==0 || a.z==1 || a.z==3) entry.wire_cost+=5;
        }
        return entry;
    }
    size_t store(size_t net,NetRoute route) {
        auto [id,inserted]=intern(net,route);
        if (inserted) pool.push_back(describe_tree(net,std::move(route)));
        return id;
    }
    size_t landing(Node a) const { return grid.index({a.col,a.track,1}); }

    // A contact is lost even if a foreign M0 pad only shadows it. Charge
    // every candidate M0 vertex whose printed halo reaches this contact.
    std::vector<int> protect_landings(const Tracks& active,const Candidate& member,size_t net) const {
        std::vector<int> costs(active.node_count());
        for (size_t other:net_ids) if (other!=net && !member.genes[other]) {
            for (const auto& group:jobs[other].contacts) price_access_group(active,group,costs);
        }
        return costs;
    }
    void reroute(Candidate& member,NetOrder policy={}) {
        auto order=net_ids;
        shuffle_job(order);
        Tracks tracks=grid;
        for (auto id:member.genes) if (id) occupy(tracks,id);
        policy.apply(order,tracks,jobs,member.genes);
        CutRows rows=compulsory;
        auto restore=[&] {
            tracks=grid;
            rows=compulsory;
            for (size_t i:net_ids) if (auto id=member.genes[i]) {
                occupy(tracks,id);
                record_cut_route(rows,entry(id).route,i);
            }
        };
        for (size_t i:net_ids) if (auto id=member.genes[i]) record_cut_route(rows,entry(id).route,i);
        std::map<size_t,Node> avoid;
        std::set<size_t> repaired;
        // A failed repair must not discard the previous complete owner.
        std::optional<std::pair<size_t,size_t>> displaced;
        for (size_t slot=0;slot<order.size();++slot) {
            auto net=order[slot];
            if (tracks.expired()) break;
            if (member.genes[net]) continue;
            auto key=member.genes;
            key[net]=static_cast<std::size_t>(-1);
            std::vector<std::size_t> links(jobs[net].spanning_tree.size());
            std::iota(links.begin(),links.end(),0);
            shuffle_job(links);
            key.insert(key.end(),links.begin(),links.end());
            auto found=attempts.find(key);
            std::size_t id=0;
            CutWitness blockers;
            auto ban=avoid.find(net);
            if (found!=attempts.end() && ban==avoid.end() && !cut_history.updates) id=found->second;
            else {
                std::vector<int> costs;
                if (grid.physical_rows && grid.static_m0_protection) {
                    costs=protect_landings(tracks,member,net);
                    tracks.landing_cost=&costs;
                }
                BranchCutCheck check{rows,int(net),n7::x(grid.last)+n7::pitch,cut_intercepts,{},0,rows.empty() ? nullptr:&cut_history};
                std::optional<Tracks> detour;
                if (!compulsory_keepouts.empty() || ban!=avoid.end()) {
                    detour=tracks;
                    detour->owner_prices=cut_history.for_owner(net);
                    if (!compulsory_keepouts.empty())
                        for (size_t k=0;k<detour->blocked.size();++k)
                            detour->blocked[k]|=compulsory_keepouts[net][k];
                    if (ban!=avoid.end()) Tracks::mark(detour->blocked,detour->index(ban->second));
                }
                auto route=route_job(detour ? *detour:tracks,jobs[net],links,rows.empty() ? nullptr:&check);
                blockers=check.blockers;
                if (!route && !blockers.empty() && !tracks.expired()) {
                    // A later connection may need a landing chosen by an
                    // earlier branch of this same tree. Route that connection
                    // first, then rebuild the tree around it.
                    auto retry=links;
                    auto edge=std::find(retry.begin(),retry.end(),check.failed_link);
                    if (edge!=retry.begin() && edge!=retry.end()) {
                        std::rotate(retry.begin(),edge,std::next(edge));
                        ++tree_retries;
                        route=route_job(detour ? *detour:tracks,jobs[net],retry,&check);
                        if (!check.blockers.empty()) blockers=std::move(check.blockers);
                    }
                }
                tracks.landing_cost=nullptr;
                if (route) id=store(net,std::move(*route));
                if (attempts.size()>=16384) attempts.clear();
                if (ban==avoid.end() && !cut_history.updates && (id || blockers.empty())) attempts.emplace(std::move(key),id);
            }
            if (displaced) {
                if (!id) {
                    auto [owner,old]=*displaced;
                    member.genes[owner]=old;
                    avoid.erase(owner);
                    restore();
                }
                displaced.reset();
            }
            member.genes[net]=id;
            if (id) {
                occupy(tracks,id);
                record_cut_route(rows,entry(id).route,net);
            } else if (!repaired.count(net) && !tracks.expired()) {
                // Reopen the conflict site, let the failed net choose its route
                // first, then retry the displaced owner away from its old site.
                auto excluded=repaired;
                while (auto victim=cut_victim(blockers,net,member.genes,excluded,jobs)) {
                    auto [owner,node]=*victim;
                    excluded.insert(owner);
                    if (slot_result) slot_result->contests.emplace_back(net,owner,node);
                    auto action=pair_windows.observe(net,owner,node);
                    cut_history.contest(grid,owner,node);
                    if (action==PairWindows::Action::Hold) {++held_swaps;continue;}
                    if (action==PairWindows::Action::Joint) {
                        ++joint_calls;
                        auto saved=member.genes[owner];
                        member.genes[owner]=0;
                        restore();
                        auto pair=joint_cut_routes(tracks,rows,{&jobs[net],&jobs[owner]},
                            {net,size_t(owner)},{&compulsory_keepouts[net],&compulsory_keepouts[owner]},
                            node,cut_history,cut_intercepts,joint_trials,worker_seeds);
                        if (pair) {
                            member.genes[net]=store(net,std::move((*pair)[0]));
                            member.genes[owner]=store(owner,std::move((*pair)[1]));
                            ++joint_commits;++cut_rips;++cut_hotspots[{net,owner,node}];
                            restore();break;
                        }
                        // Keep the occupied tree after a failed joint search.
                        // Explore another participant instead of reprising
                        // the same unilateral eviction on the next pass.
                        member.genes[owner]=saved;
                        restore();continue;
                    }
                    displaced=std::make_pair(size_t(owner),member.genes[owner]);
                    member.genes[owner]=0;
                    repaired.insert(net);repaired.insert(owner);
                    avoid[owner]=node;
                    order.insert(order.begin()+slot+1,{net,size_t(owner)});
                    ++cut_hotspots[{net,owner,node}];
                    ++cut_rips;restore();break;
                }
            }
        }
        if (displaced) member.genes[displaced->first]=displaced->second;
        score(member);
    }
    void score(Candidate& member) {
        long long cost=0;
        std::size_t connected=0;
        for (auto id:member.genes) if (id) {
            ++connected;
            cost+=entry(id).wire_cost;
        }
        if (!grid.physical_rows) {
            std::vector<const NetRoute*> owners;
            for (auto id : member.genes) if (id) owners.push_back(&entry(id).route);
            const auto plan=n7::plan_cuts(owners,n7::x(grid.last)+n7::pitch);
            cost+=1000LL*plan.violations+plan.cuts.size();
            if (grid.plan_contacts) {
                cost+=1000LL*n7::contact_window(owners,grid.last,grid.bridge).conflicts;
                if (!n7::diffusion_vias_colorable(owners)) cost+=1000;
            }
        }
        int landing_errors=0;
        if (grid.devices_layout && connected==jobs.size()) {
            std::vector<NetRoute> routes;
            for (auto id:member.genes) routes.push_back(entry(id).route);
            for (int r=0;r<grid.physical_rows;++r) {
                auto row=n7::row_view(*grid.devices_layout,r);
                auto nets=n7::device_access(routes,r);
                std::vector<const NetRoute*> owners;
                for (const auto& net:nets) owners.push_back(&net);
                landing_errors+=n7::native_cuts(owners,n7::width(row)).violations;
                landing_errors+=!n7::contacts_clear(row,nets);
                if (row.plan_contacts) landing_errors+=n7::contact_window(owners,n7::last_column(row),row.md_bridge).conflicts;
            }
        }
        size_t outstanding=0;
        if (grid.physical_rows && connected && connected<jobs.size() && escape_mode()==EscapeMode::Explore) {
            // Compare equal-net-count forests by the work still to do. A
            // missing high-fanout tree otherwise looks attractive because
            // omitting its long branches makes the partial wire cost small.
            for (size_t i:net_ids) if (!member.genes[i]) outstanding+=jobs[i].contacts.size();
        }
        if (price_upper && connected==jobs.size() && !landing_errors) {
            for (auto id:member.genes) {
                const auto& tree=entry(id).route;
                for (const auto& [a,b]:tree.edges)
                    cost+=upper_edge_cost(a.z,b.z,tree.pin.z<0);
            }
        }
        member.fitness=forest_fitness(jobs.size(),connected,cost,landing_errors,outstanding);
    }
    // Revisit recurrent conflicts on the best surviving geometries. During
    // crossover a pair's old owner and the surrounding obstacles may both
    // have changed since its last transaction.
    void finish_pairs(std::vector<Candidate>& population) {
        // A sealed contact may prevent A* from reaching a cut conflict at all.
        // Probe the current landing owners even without any historical pairs.
        if (grid.expired()) return;
        auto best_first=[](const Candidate& a,const Candidate& b){return a.fitness>b.fitness;};
        std::set<std::vector<size_t>> tried;
        for (auto& member:population) {
            if (grid.expired() || tried.size()>=4) break;
            auto missing=std::count(member.genes.begin(),member.genes.end(),0);
            if (!missing || missing>2 || !tried.insert(member.genes).second) continue;
            using Conflict=std::tuple<unsigned,size_t,size_t,Node>;
            std::vector<Conflict> windows;
            for (const auto& [pair,group]:pair_windows.pairs) {
                auto [a,b]=pair;
                if (member.genes[a]) std::swap(a,b);
                if (member.genes[a] || !member.genes[b]) continue;
                for (auto w:group) if (w.visits>=2 &&
                    Tracks::has(entry(member.genes[b]).occupied,grid.index(w.center)))
                    windows.emplace_back(w.visits,a,b,w.center);
            }
            for (size_t a:net_ids) if (!member.genes[a]) for (const auto& terminals:jobs[a].contacts) {
                std::vector<std::pair<size_t,Node>> walls;
                bool sealed=true;
                for (Node n:terminals) {
                    auto k=landing(n);
                    bool open=true;
                    for (size_t b:net_ids) if (member.genes[b]) {
                        const auto& line=entry(member.genes[b]);
                        if (!Tracks::has(line.keepout,k)) continue;
                        open=false;
                        for (int c=std::max(0,n.col-1);c<=std::min(grid.last,n.col+1);++c) {
                            Node pad{c,n.track,1};
                            if (Tracks::has(line.occupied,grid.index(pad))) walls.emplace_back(b,pad);
                        }
                    }
                    if (open) {sealed=false;break;}
                }
                if (sealed) for (auto [b,site]:walls)
                    windows.emplace_back(std::numeric_limits<unsigned>::max(),a,b,site);
            }
            std::sort(windows.rbegin(),windows.rend());
            windows.erase(std::unique(windows.begin(),windows.end()),windows.end());
            for (auto [count,a,b,site]:windows) {
                (void)count;
                if (grid.expired()) break;
                if (member.genes[a] || !Tracks::has(entry(member.genes[b]).occupied,grid.index(site))) continue;
                auto tracks=grid;
                CutRows rows=compulsory;
                for (auto net:net_ids) if (net!=b && member.genes[net]) {
                    occupy(tracks,member.genes[net]);
                    record_cut_route(rows,entry(member.genes[net]).route,net);
                }
                ++joint_calls;
                auto result=joint_cut_routes(tracks,rows,{&jobs[a],&jobs[b]},{a,b},
                    {&compulsory_keepouts[a],&compulsory_keepouts[b]},site,
                    cut_history,cut_intercepts,joint_trials,worker_seeds);
                if (!result) continue;
                Candidate candidate=member;
                candidate.genes[a]=store(a,std::move((*result)[0]));
                candidate.genes[b]=store(b,std::move((*result)[1]));
                score(candidate);
                if (best_first(candidate,member)) {
                    ++joint_commits;++cut_rips;++cut_hotspots[{a,b,site}];
                    member=std::move(candidate);
                    if (std::all_of(member.genes.begin(),member.genes.end(),[](auto id){return id!=0;})) break;
                }
            }
        }
        std::stable_sort(population.begin(),population.end(),best_first);
    }
    bool inherit(Tracks& reserved,CutRows& rows,const RoutedNet& net,size_t i) {
        for (std::size_t k=0;k<net.occupied.size();++k)
            if (net.occupied[k]&reserved.blocked[k]) return false;
        auto contacts=reserved.contacts;
        for (const auto& pt:net.route.terminals)
            if (!contacts.add({pt.col,pt.y/18,0})) return false;
        auto proposed=rows;
        if (!proposed.empty()) {
            record_cut_route(proposed,net.route,i);
            for (const auto& row:proposed)
                if (!n7::cut_conflict(row,n7::x(grid.last)+n7::pitch).empty()) {
                    ++cut_intercepts;
                    return false;
                }
        }
        if (!reserved.accept_pin_access(net.route,net.occupied)) return false;
        rows=std::move(proposed);
        reserved.contacts=std::move(contacts);
        reserved.reserve(net.occupied,net.keepout);
        return true;
    }

    // A free exit can still lead into a wall on an upper layer. Route through
    // priced incumbents once and identify the actual owners along that path.
    std::optional<NetRoute> probe_corridor(const Candidate& parent,size_t target) {
        auto prices=cut_history.prices;
        for (auto id:parent.genes) if (id) add_corridor_prices(entry(id).keepout,prices);
        auto probe=grid;
        probe.cut_prices=&prices;
        for (size_t k=0;k<probe.blocked.size();++k) probe.blocked[k]|=compulsory_keepouts[target][k];
        std::vector<size_t> links(jobs[target].spanning_tree.size());
        std::iota(links.begin(),links.end(),0);
        shuffle_job(links);
        BranchCutCheck check{compulsory,int(target),n7::x(grid.last)+n7::pitch,cut_intercepts,{},0,nullptr};
        return route_job(probe,jobs[target],links,&check);
    }
    release::Owners corridor_owners(const Candidate& parent,size_t target) {
        auto route=probe_corridor(parent,target);
        if (!route) return {};
        auto trial=describe_tree(target,std::move(*route));
        release::Owners owners;
        for (size_t i:net_ids) if (auto id=parent.genes[i]) {
            const auto& halo=entry(id).keepout;
            for (size_t k=0;k<halo.size();++k)
                if (halo[k]&trial.occupied[k]) {owners.push_back(i);break;}
        }
        return owners;
    }

    // Route the missing net first and restore *every* displaced tree against
    // its real geometry. No other incumbent may move during this transaction.
    bool transact(Candidate& parent,size_t target,release::Owners owners,unsigned& target_ok) {
        auto trial=parent;
        for (size_t i:owners) trial.genes[i]=0;
        auto tracks=grid;
        auto rows=compulsory;
        for (size_t i:net_ids) if (auto id=trial.genes[i]) {
            occupy(tracks,id);
            record_cut_route(rows,entry(id).route,i);
        }
        shuffle_job(owners);
        owners.insert(owners.begin(),target);
        for (size_t net:owners) {
            if (tracks.expired()) return false;
            auto free=tracks;
            for (size_t k=0;k<free.blocked.size();++k) free.blocked[k]|=compulsory_keepouts[net][k];
            auto prices=protect_landings(free,trial,net);
            free.landing_cost=&prices;
            free.owner_prices=cut_history.for_owner(net);
            std::vector<size_t> links(jobs[net].spanning_tree.size());
            std::iota(links.begin(),links.end(),0);
            shuffle_job(links);
            BranchCutCheck check{rows,int(net),n7::x(grid.last)+n7::pitch,cut_intercepts,{},0,nullptr};
            auto route=route_job(free,jobs[net],links,&check);
            if (!route) return false;
            auto id=store(net,std::move(*route));
            if (!inherit(tracks,rows,entry(id),net)) return false;
            if (net==target) ++target_ok;
            trial.genes[net]=id;
        }
        score(trial);
        if (grid.expired() || trial.fitness<=parent.fitness ||
            (trial.fitness<2 && std::find(trial.genes.begin(),trial.genes.end(),0)==trial.genes.end()))
            return false;
        parent=std::move(trial);
        return true;
    }

    void exchange_trees(Candidate& best,Config::Clock::time_point until) {
        ForestExchange exchange(jobs,master_seed);
        auto current=best;
        auto open=[](const Candidate& c){return std::count(c.genes.begin(),c.genes.end(),0);};
        int moves=0,recovered=0,stale=0;
        const auto initial=open(best);
        for (int attempt=0;attempt<4096 && !grid.expired() && Config::Clock::now()<until;++attempt) {
            if (++stale>48) {
                current=best;
                exchange.restart();
                stale=0;
            }
            auto target=exchange.choose(current.genes);
            if (target==jobs.size()) break;
            Tracks tracks=grid;
            tracks.deadline=until;
            auto rows=compulsory;
            std::vector<size_t> flexible;
            std::vector<int> prices(grid.node_count());
            for (auto i:exchange.order) if (auto id=current.genes[i]) {
                if (exchange.frozen(i)) {
                    occupy(tracks,id);
                    record_cut_route(rows,entry(id).route,i);
                } else {
                    flexible.push_back(i);
                    exchange.charge(i,entry(id).keepout,prices);
                }
            }
            tracks.cut_prices=&prices;
            auto tree=exchange.connect(tracks,rows,target,compulsory_keepouts[target],cut_intercepts);
            if (!tree) {
                exchange.failed(target);
                continue;
            }
            auto trial=current;
            auto id=store(target,std::move(*tree));
            if (!inherit(tracks,rows,entry(id),target)) continue;
            trial.genes[target]=id;
            tracks.cut_prices=nullptr;
            std::vector<size_t> ejected;
            for (auto i:flexible) {
                if (inherit(tracks,rows,entry(current.genes[i]),i)) continue;
                ejected.push_back(i);
                trial.genes[i]=0;
            }
            exchange.shuffle(ejected);
            int lost=0;
            for (auto i:ejected) {
                auto route=exchange.connect(tracks,rows,i,compulsory_keepouts[i],cut_intercepts);
                if (route) {
                    auto replacement=store(i,std::move(*route));
                    if (inherit(tracks,rows,entry(replacement),i)) {
                        trial.genes[i]=replacement;
                        ++recovered;
                        continue;
                    }
                }
                exchange.displaced(i);
                if (++lost>1) break;
            }
            if (tracks.expired()) break;
            if (lost>1) continue;
            exchange.commit(target);
            ++moves;
            current=std::move(trial);
            if (!lost) {
                score(current);
                if (current.fitness>best.fitness) {
                    best=current;
                    stale=0;
                }
                if (best.fitness>=2) break;
            }
        }
        search_log("forest-exchange moves=",moves," restored=",recovered,
                   " missing=",initial," remaining=",open(best));
    }


    void finish_release(std::vector<Candidate>& population) {
        unsigned attempts=0,multi=0,target_ok=0,commits=0;
        std::set<std::vector<size_t>> tried;
        for (auto& member:population) {
            if (grid.expired() || tried.size()>=3) break;
            auto missing=std::count(member.genes.begin(),member.genes.end(),0);
            if (!missing || missing>2 || !tried.insert(member.genes).second) continue;
            for (size_t target:net_ids) if (!member.genes[target] && !grid.expired()) {
                release::Owners connected;
                for (size_t i:net_ids) if (member.genes[i]) connected.push_back(i);
                auto plans=release::exits(grid,jobs[target],compulsory_keepouts[target],connected,
                    [&](size_t i)->const Tracks::Bits& {return entry(member.genes[i]).keepout;});
                if (plans.empty()) continue;
                if (plans.front().size()<=1) {
                    auto owners=corridor_owners(member,target);
                    if (!owners.empty() && owners.size()<=release::max_owners &&
                        std::find(plans.begin(),plans.end(),owners)==plans.end())
                        plans.insert(plans.begin(),std::move(owners));
                }
                if (plans.size()>3) plans.resize(3);
                for (const auto& owners:plans) {
                    if (owners.empty() || grid.expired()) continue;
                    ++attempts;
                    multi+=owners.size()>1;
                    if (transact(member,target,owners,target_ok)) {++commits;break;}
                }
            }
            if (member.fitness>=2) break;
        }
        if (commits) std::stable_sort(population.begin(),population.end(),
            [](const Candidate& a,const Candidate& b){return a.fitness>b.fitness;});
        if (attempts) search_log("joint-release attempts=",attempts," multi=",multi," target_ok=",target_ok,
            " commits=",commits," rollbacks=",attempts-commits," closed=",population.front().fitness>=2);
    }

    // Recombine archived whole-net trees. A geometric overlap is a cheap
    // necessary rejection; replay every selected donor with the ordinary pin,
    // cut and contact checks. Bound the search even if no combination exists.
    void combine_trees(Candidate& elite,size_t budget) {
        std::vector<std::vector<size_t>> donors(jobs.size());
        for (size_t id=1;id<=pool.size();++id) donors[entry(id).net].push_back(id);
        for (size_t i:net_ids) {
            auto& choices=donors[i];
            if (choices.empty()) return;
            shuffle_job(choices);
            if (choices.size()>32) choices.resize(32);
            if (auto id=elite.genes[i]) {
                choices.erase(std::remove(choices.begin(),choices.end(),id),choices.end());
                choices.insert(choices.begin(),id);
            }
        }
        Candidate child{std::vector<size_t>(jobs.size())};
        auto search=[&](auto&& self,const Tracks& tracks,const CutRows& rows,size_t left)->bool {
            if (!left) {
                score(child);
                return child.fitness>=2;
            }
            size_t target=0;
            std::vector<size_t> best;
            for (size_t i:net_ids) if (!child.genes[i]) {
                std::vector<size_t> possible;
                for (auto id:donors[i]) {
                    const auto& bits=entry(id).occupied;
                    size_t k=0;
                    while (k<bits.size() && !(bits[k]&tracks.blocked[k])) ++k;
                    if (k==bits.size()) possible.push_back(id);
                    if (!best.empty() && possible.size()>=best.size()) break;
                }
                if (possible.empty()) return false;
                if (best.empty() || possible.size()<best.size()) {target=i;best=std::move(possible);}
            }
            for (auto id:best) {
                if (!budget || tracks.expired()) break;
                --budget;
                auto next=tracks;
                auto cuts=rows;
                if (!inherit(next,cuts,entry(id),target)) continue;
                child.genes[target]=id;
                if (self(self,next,cuts,left-1)) return true;
                child.genes[target]=0;
            }
            return false;
        };
        if (search(search,grid,compulsory,jobs.size())) elite=std::move(child);
    }

    // Find a legal tree for an absent net on the fixed placement. A foreign
    // tree is a price during this probe and a hard obstacle during replay.
    // This can reopen an interior corridor even if every landing is free.
    Candidate insert_missing(const Candidate& parent,std::optional<size_t> first={}) {
        auto order=net_ids;
        shuffle_job(order);
        auto missing=std::find_if(order.begin(),order.end(),[&](size_t i){return !parent.genes[i];});
        if (missing==order.end()) return parent;
        const auto target=first.value_or(*missing);
        auto tree=probe_corridor(parent,target);
        if (!tree) return parent;

        Candidate result{std::vector<size_t>(jobs.size())};
        Tracks reserved=grid;
        auto rows=compulsory;
        auto id=store(target,std::move(*tree));
        occupy(reserved,id);
        record_cut_route(rows,entry(id).route,target);
        result.genes[target]=id;
        for (auto i:order) if (auto old=parent.genes[i])
            if (inherit(reserved,rows,entry(old),i)) result.genes[i]=old;
        reroute(result);
        return result;
    }
    void describe_conflicts(const Candidate& best,placement::RouteConflict& out) const {
        for (size_t i:net_ids) if (!best.genes[i]) {
            ++out.missing;
            const auto& job=jobs[i];
            for (size_t group=0;group<job.contacts.size();++group) {
                const size_t first=out.sites.size();
                bool sealed=true;
                for (Node n:job.contacts[group]) {
                    placement::ConflictSite site{job.name,group,n.col,n.track,1,false,{}};
                    for (auto b:net_ids) if (auto id=best.genes[b])
                        if (Tracks::has(entry(id).keepout,landing(n))) site.blockers.push_back(jobs[b].name);
                    sealed &= !site.blockers.empty() || Tracks::has(grid.blocked,grid.index({n.col,n.track,0}));
                    out.sites.push_back(std::move(site));
                }
                for (size_t j=first;j<out.sites.size();++j) out.sites[j].sealed=sealed;
            }
            // A recurrent cut conflict can be interior to a branch. Only
            // attribute it to an owner which still occupies the witness site.
            for (const auto& [pair,windows]:pair_windows.pairs) {
                if (pair.first!=i && pair.second!=i) continue;
                auto owner=pair.first==i ? pair.second : pair.first;
                auto id=best.genes[owner];
                if (!id) continue;
                for (const auto& w:windows) if (Tracks::has(entry(id).occupied,grid.index(w.center)))
                    out.sites.push_back({job.name,std::nullopt,w.center.col,w.center.track,
                                         w.center.z,false,{jobs[owner].name}});
            }
        }
    }
    // Continue the surviving forest. Release the owners of one contested
    // landing and give its unresolved tree first access during ordinary replay.
    Candidate reopen_landing(Candidate member,size_t target,size_t slot) {
        // Alternate corridor insertion and landing release. Only even slots
        // select an owner set, so advance its index once per pair of slots.
        if (slot%2) return insert_missing(member,target);
        std::vector<std::vector<size_t>> choices;
        for (const auto& group:jobs[target].contacts) for (Node n:group) {
            std::vector<size_t> owners;
            for (auto i:net_ids) if (auto id=member.genes[i])
                if (Tracks::has(entry(id).keepout,landing(n))) owners.push_back(i);
            if (!owners.empty() && owners.size()<=3) choices.push_back(std::move(owners));
        }
        if (choices.empty()) return insert_missing(member,target);
        std::sort(choices.begin(),choices.end());
        choices.erase(std::unique(choices.begin(),choices.end()),choices.end());
        for (auto i:choices[(slot/2)%choices.size()]) member.genes[i]=0;
        reroute(member,{true,target});
        return member;
    }
    // A free pad can be stranded between foreign wires, and a multi-drop
    // tree can have several such groups at once. Collect direct M1 exits,
    // then greedily reopen one per group, reusing removals across groups.
    // This is only a mutation: the retained parent and all hard checks stay.
    Candidate reopen_exits(Candidate member,size_t target) {
        using Owners=std::vector<size_t>;
        std::vector<std::vector<Owners>> groups;
        for (const auto& group:jobs[target].contacts) {
            std::vector<Owners> choices;
            for (Node a:group) for (int x=a.col-a.col%2;x<=a.col+a.col%2;x+=2) {
                const std::array<size_t,5> path{grid.index({a.col,a.track,0}),landing(a),
                    grid.index({x,a.track,1}),grid.index({x,a.track,2}),grid.index({x,a.track,3})};
                auto blocks=[&](const Tracks::Bits& mask) {
                    return std::any_of(path.begin(),path.end(),[&](size_t k){return Tracks::has(mask,k);});
                };
                if (blocks(grid.blocked) || blocks(compulsory_keepouts[target])) continue;
                Owners owners;
                for (size_t i:net_ids) if (auto id=member.genes[i])
                    if (blocks(entry(id).keepout)) owners.push_back(i);
                choices.push_back(std::move(owners));
            }
            if (choices.empty() || std::any_of(choices.begin(),choices.end(),
                    [](const auto& o){return o.empty();})) continue;
            shuffle_job(choices);
            groups.push_back(std::move(choices));
        }
        if (groups.empty()) return insert_missing(member,target);
        std::stable_sort(groups.begin(),groups.end(),[](const auto& a,const auto& b){return a.size()<b.size();});
        for (const auto& exits:groups) {
            auto cost=[&](const Owners& owners) {
                return std::count_if(owners.begin(),owners.end(),[&](size_t i){return member.genes[i];});
            };
            const auto& best=*std::min_element(exits.begin(),exits.end(),
                [&](const auto& a,const auto& b){return cost(a)<cost(b);});
            for (auto owner:best) if (member.genes[owner]) {
                member.genes[owner]=0;
                ++targeted_rips;
            }
        }
        reroute(member,{true,target});
        return member;
    }
    Candidate child(const Candidate& p, const Region& remove_p,
                    const Candidate& q, const Region& remove_q) {
        Candidate result{std::vector<std::size_t>(jobs.size())};
        Tracks reserved=grid;
        CutRows rows=compulsory;
        for (int pass=0;pass<2;++pass) {
            const auto& parent=pass==0?p:q;
            const auto& region=pass==0?remove_p:remove_q;
            for (auto i:net_ids) {
                auto id=parent.genes[i];
                if (!id || result.genes[i]) continue;
                const auto& net=entry(id);
                if (region.hits(net.route)) continue;
                if (inherit(reserved,rows,net,i)) result.genes[i]=id;
            }
        }
        reroute(result);
        return result;
    }
    void mutate(Candidate& member,double probability) {
        if (uniform()>probability) return;
        if (grid.physical_rows) {
            // For a completely sealed terminal group reopen a real landing
            // by evicting all owners of that site (including spacing halos).
            std::vector<size_t> victims;
            std::optional<size_t> first;
            for (size_t net:net_ids) if (!member.genes[net]) {
                for (const auto& group:jobs[net].contacts) {
                    std::vector<size_t> cheapest;
                    for (Node a:group) {
                        std::vector<size_t> owners;
                        for (size_t other:net_ids) if (auto id=member.genes[other])
                            if (Tracks::has(entry(id).keepout,landing(a))) owners.push_back(other);
                        if (owners.empty()) {cheapest.clear();break;}
                        if (cheapest.empty() || owners.size()<cheapest.size()) cheapest=std::move(owners);
                    }
                    if (!cheapest.empty() && (!first || cheapest.size()<victims.size())) {
                        first=net;victims=std::move(cheapest);
                    }
                }
            }
            if (first) {
                for (auto owner:victims) member.genes[owner]=0;
                targeted_rips+=victims.size();
                reroute(member,{true,first});
                return;
            }
        }
        int a=roll(grid.last+1), b=roll(grid.last+1);
        int c=roll(grid.top+1)*18, d=roll(grid.top+1)*18;
        Region cut{std::min(a,b),std::min(c,d),std::max(a,b),std::max(c,d)};
        for (auto& id:member.genes)
            if (id && cut.hits(entry(id).route)) id=0;
        reroute(member);
    }
    Population(const Population& parent,Slot& output,unsigned generation,unsigned k)
        :grid(parent.grid),jobs(parent.jobs),snapshot(&parent),slot_result(&output),master_seed(parent.master_seed),
         compulsory(parent.compulsory),cut_history(parent.cut_history),pair_windows(parent.pair_windows),
         compulsory_keepouts(parent.compulsory_keepouts),interned(jobs.size()),net_ids(parent.net_ids) {
        std::seed_seq seed{uint32_t(master_seed),uint32_t(uint64_t(master_seed)>>32),generation,k};
        rng.seed(seed);
        worker_seeds.seed(seed);
        grid.contacts.detach_cache();
        price_upper=parent.price_upper;
        // Retain the original path costs in two of every three slots.
        grid.prefer_lower=price_upper && k%3==2;
        if (grid.physical_rows) grid.cut_prices=&cut_history.prices;
        cut_history.journal=&output.hits;
        if (grid.diagnostics) grid.diagnostics=&output.diagnostics;
        if (grid.failures) grid.failures=&output.failures;
    }

    void merge_observations(const Slot& slot) {
        SlotStats::merge(slot.stats);
        for (size_t k:slot.hits) cut_history.hit(k);
        for (auto [a,b,n]:slot.contests) {
            pair_windows.observe(a,b,n);
            cut_history.contest(grid,b,n);
        }
        if (grid.failures) for (const auto& [key,value]:slot.failures.edges) {
            auto& sample=grid.failures->edges[key];
            if (!sample.count) sample.cuts=value.cuts;
            sample.count+=value.count;
        }
        if (grid.diagnostics) for (const auto& [name,f]:slot.diagnostics.nets) {
            auto& target=grid.diagnostics->nets[name];
            target.left=std::min(target.left,f.left); target.right=std::max(target.right,f.right);
            target.first_row=std::min(target.first_row,f.first_row); target.last_row=std::max(target.last_row,f.last_row);
            target.blockers.insert(f.blockers.begin(),f.blockers.end());
            target.cut_rows.insert(f.cut_rows.begin(),f.cut_rows.end());
        }
    }

    // Both one-worker and parallel evaluations read exactly the same generation.
    // Local gene IDs above the snapshot size are translated only after all joins.
    template<class Build>
    std::vector<Candidate> evaluate(unsigned generation,size_t size,unsigned threads,Build build) {
        std::vector<Slot> slots(size);
        std::atomic<size_t> next{0};
        auto work=[&] {
            for (;;) {
                size_t k=next.fetch_add(1,std::memory_order_relaxed);
                if (k>=size || grid.expired()) return;
                auto& out=slots[k];
                Population worker(*this,out,generation,k);
                out.member=build(worker,k);
                out.complete=!grid.expired();
                out.additions=std::move(worker.pool);
                out.stats=std::move(static_cast<SlotStats&>(worker));
            }
        };
        std::vector<std::future<void>> workers;
        for (unsigned i=1;i<threads;++i) workers.push_back(std::async(std::launch::async,work));
        work();
        for (auto& task:workers) task.get();
        // Slots can finish out of order. Merge only complete members and
        // their local route IDs in slot order, even if the batch timed out.
        const size_t base=pool.size();
        std::vector<Candidate> result;
        result.reserve(slots.size());
        for (auto& slot:slots) {
            if (!slot.complete) continue;
            merge_observations(slot);
            std::vector<size_t> ids;
            for (auto& route:slot.additions) {
                auto [id,inserted]=intern(route.net,route.route);
                if (inserted) pool.push_back(std::move(route));
                ids.push_back(id);
            }
            for (auto& id:slot.member.genes) if (id>base) id=ids.at(id-base-1);
            result.push_back(std::move(slot.member));
        }
        return result;
    }
public:
    Population(Tracks tracks,const std::vector<Job>& requested,unsigned long seed)
        : grid(std::move(tracks)),jobs(requested),master_seed(seed),rng(seed),worker_seeds(seed),
          cut_history(grid.physical_rows ? grid.node_count():0),
          interned(jobs.size()),net_ids(jobs.size()) {
        for (const auto& job:jobs) for (const auto& group:job.contacts) for (Node a:group)
            Tracks::mark(grid.devices,grid.index({a.col,a.track,0}));
        std::iota(net_ids.begin(),net_ids.end(),0);
        compulsory.resize(grid.physical_rows);
        if (grid.physical_rows) {
            if (grid.devices_layout) grid.contacts.initialize(*grid.devices_layout,grid.physical_rows,grid.deadline);
            grid.cut_prices=&cut_history.prices;
            // A one-site physical terminal must own its M0 pad in every
            // completed tree. Include it before a different net takes a cut
            // or biased via that makes this future terminal impossible.
            compulsory_keepouts.assign(net_ids.size(),Tracks::Bits(grid.blocked.size()));
            for (const auto& [n,owner]:compulsory_anchors(jobs)) {
                record_cut_node(compulsory,n,owner);
                for (size_t i:net_ids) if (i!=owner) grid.mark_keepout(compulsory_keepouts[i],n);
            }
        }
    }
    // A complete local witness has no open landing to repair. Try to
    // remove expensive detours, keeping the prior tree on every failed edit.
    bool shorten(Candidate& best,bool refine) {
        price_upper=grid.prefer_lower=true;
        // Different nets may not share printed metal. Cache the union
        // length on each tree so an edit only measures new geometry.
        using Cost=std::pair<long long,size_t>;
        std::map<size_t,Cost> cache;
        auto measure=[&](size_t id) {
            auto [pos,fresh]=cache.try_emplace(id);
            if (fresh) {
                const auto& route=entry(id).route;
                n7::RowGeometry g;
                g.boxes=n7::routed_metals(route,n7::x(grid.last)+n7::pitch,grid.physical_rows*n7::height);
                std::set<Node> vias;
                for (const auto& [a,b]:route.edges)
                    for (auto p:{a,b}) if (p.z>=2 && !(p.z%2)) vias.insert({p.col,p.y/18,p.z});
                pos->second={n7::wiring_span(g).cost(),vias.size()};
            }
            return pos->second;
        };
        auto cost=[&](const Candidate& candidate) {
            Cost total{};
            for (auto id:candidate.genes) {
                auto [length,vias]=measure(id);
                total.first+=length;
                total.second+=vias;
            }
            return total;
        };
        std::vector<std::pair<long long,size_t>> order;
        for (auto i:net_ids) {
            auto weight=measure(best.genes[i]).first;
            if (weight) order.emplace_back(-weight,i);
        }
        std::sort(order.begin(),order.end());
        size_t tried=0,changed=0;
        auto current=cost(best);
        // Other trees may use space released earlier in the sweep.
        // Always keep a complete witness and the existing deadline.
        const int sweeps=refine ? 16:3;
        const size_t limit=refine ? 512:96;
        for (int pass=0;pass<sweeps && !grid.expired() && tried<limit;++pass) {
            if (refine) {
                // The memoized path depends on the edge costs of this sweep.
                attempts.clear();
                grid.via_cost=(pass%4)*6;
                grid.upper_cost=pass%2 ? 12:4;
                if (pass) shuffle_job(order);
            }
            for (const auto& item:order) {
                if (grid.expired() || tried>=limit) break;
                ++tried;
                auto trial=best;
                trial.genes[item.second]=0;
                if (refine && pass>=4) {
                    // Reopen neighbors whose spacing halos overlap, even for fully connected trees.
                    const auto& halo=entry(best.genes[item.second]).keepout;
                    std::vector<size_t> peers;
                    for (size_t i:net_ids) if (i!=item.second) {
                        const auto& other=entry(best.genes[i]).keepout;
                        for (size_t k=0;k<halo.size();++k) if (halo[k]&other[k]) {
                            peers.push_back(i);
                            break;
                        }
                    }
                    shuffle_job(peers);
                    for (size_t k=0;k<std::min(peers.size(),size_t(1+pass%3));++k)
                        trial.genes[peers[k]]=0;
                }
                reroute(trial);
                if (trial.fitness<2 || trial.genes==best.genes) continue;
                auto after=cost(trial);
                if (after<current) {
                    current=after;
                    best=std::move(trial);
                    ++changed;
                }
            }
            std::reverse(order.begin(),order.end());
        }
        search_log("shorten tried=",tried," changed=",changed);
        return changed!=0;
    }

    Candidate transfer_forest(const std::vector<NetRoute>& prior,placement::RouteConflict* trace) {
        Candidate witness{std::vector<size_t>(jobs.size())};
        auto tracks=grid;
        auto cuts=compulsory;
        for (size_t i:net_ids) {
            const auto& job=jobs[i];
            const auto old=std::find_if(prior.begin(),prior.end(),[&](const NetRoute& r){
                return r.connected && r.name==job.name && (r.pin.z>=0)==job.external;
            });
            if (old==prior.end()) continue;
            if (!connected_on_placement(*old,job) || !donor_geometry_ok(grid,*old)) continue;
            auto tree=describe_tree(i,*old);
            bool conflict=false;
            for (size_t k=0;k<tree.occupied.size();++k)
                conflict |= (tree.occupied[k]&compulsory_keepouts[i][k])!=0;
            if (grid.cpo_pairs) for (auto [a,b]:*grid.cpo_pairs)
                conflict |= Tracks::has(tree.occupied,a) && Tracks::has(tree.occupied,b);
            if (conflict || !inherit(tracks,cuts,tree,i)) continue;
            if (trace) trace->donor_indices.push_back(size_t(old-prior.begin()));
            auto [id,fresh]=intern(i,*old);
            if (fresh) pool.push_back(std::move(tree));
            witness.genes[i]=id;
        }
        score(witness);
        return witness;
    }
    void stitch(Candidate& member,const std::vector<NetRoute>& prior) {
        std::map<std::string,std::vector<const NetRoute*>> pieces;
        for (const auto& route:prior) if (route.connected && route.pin.z>=0)
            pieces[route.name].push_back(&route);
        if (std::none_of(pieces.begin(),pieces.end(),[](const auto& e){return e.second.size()>1;})) return;
        Tracks tracks=grid;
        CutRows rows=compulsory;
        for (size_t i:net_ids) if (auto id=member.genes[i]) {
            occupy(tracks,id);
            record_cut_route(rows,entry(id).route,i);
        }
        size_t cross=0,joined=0,legal=0,badgeo=0,split=0,badpin=0;
        auto cross_order=net_ids;
        std::stable_sort(cross_order.begin(),cross_order.end(),[&](size_t a,size_t b) {
            return jobs[a].contacts.size()>jobs[b].contacts.size();
        });
        for (size_t i:cross_order) if (!member.genes[i] && !tracks.expired()) {
            auto& parts=pieces[jobs[i].name];
            if (parts.size()<2 || std::any_of(parts.begin(),parts.end(),[&](auto p){return !donor_geometry_ok(grid,*p);})) continue;
            ++cross;
            auto trial=tracks;
            for (size_t k=0;k<trial.blocked.size();++k) trial.blocked[k]|=compulsory_keepouts[i][k];
            auto path=join_subtrees(trial,jobs[i],parts);
            if (!path) continue;
            ++joined;
            if (!donor_geometry_ok(grid,*path)) {++badgeo;continue;}
            if (!connected_on_placement(*path,jobs[i])) {++split;continue;}
            auto tree=describe_tree(i,*path);
            bool conflict=false;
            if (grid.cpo_pairs) for (auto [a,b]:*grid.cpo_pairs)
                conflict |= Tracks::has(tree.occupied,a) && Tracks::has(tree.occupied,b);
            if (jobs[i].external) {
                bool found=false;
                for (const auto* root:parts) {
                    tree.route.pin=path->pin=root->pin;
                    auto copy=tracks;
                    if (copy.accept_pin_access(*path,tree.occupied)) {found=true;break;}
                }
                if (!found) {++badpin;continue;}
            }
            if (conflict || !inherit(tracks,rows,tree,i)) continue;
            member.genes[i]=store(i,std::move(*path));
            ++legal;
        }
        search_log("hierarchy-stitch cross=",cross," joined=",joined," legal=",legal," badgeo=",badgeo," split=",split," badpin=",badpin);
        score(member);
    }
    std::vector<NetRoute> run(bool probe,bool* exhausted,n7::RouteEffort effort,placement::RouteConflict* conflict,const std::vector<NetRoute>* prior) {
        if (jobs.empty()) return {};
        const bool deep=effort==n7::RouteEffort::Deep;
        const bool local=effort==n7::RouteEffort::Local;

        // Mix upper-metal costs from the first independent population.
        // Inherited forests and repair passes keep their original guide.
        price_upper=grid.physical_rows && grid.levels>=6 && !prior && !local && !deep;
        const auto budget=n7::route_budget(effort);
        const size_t population_size=grid.physical_rows ? budget.population : probe ? 48:1000;
        const int max_generations=grid.physical_rows ? budget.generations : probe ? 1:5000;

        std::optional<Candidate> witness;
        // Forest replay uses physical-row masks and cut tables. The
        // single-row channel representation does not have those tables.
        if (prior && grid.physical_rows) {
            auto* trace=grid.capture_donors ? conflict:nullptr;
            witness=transfer_forest(*prior,trace);
            if (trace) trace->donor_deadline=grid.expired();
        }
        std::vector<size_t> unbound;
        if (witness) for (auto i:net_ids) if (!witness->genes[i]) unbound.push_back(i);
        if (conflict && witness) conflict->inherited=jobs.size()-unbound.size();
        if (effort==n7::RouteEffort::Replay) {
            if (conflict && witness) describe_conflicts(*witness,*conflict);
            return {};
        }
        const bool connect=effort==n7::RouteEffort::Connect;
        if (witness && prior && (connect || local || effort==n7::RouteEffort::Screen || effort==n7::RouteEffort::Assemble)) {
            stitch(*witness,*prior);
            unbound.erase(std::remove_if(unbound.begin(),unbound.end(),
                          [&](size_t i){return witness->genes[i]!=0;}),unbound.end());
        }
        if ((connect || effort==n7::RouteEffort::Assemble) && witness) {
            Candidate elite=*witness;
            for (int round=0;round<(connect ? 1:3) && elite.fitness<2 && !grid.expired();++round) {
                auto candidate=*witness;
                reroute(candidate);
                if (candidate.fitness>elite.fitness) elite=std::move(candidate);
            }
            if (!connect && elite.fitness<2 && !grid.expired()) exchange_trees(elite,grid.deadline);
            std::vector<NetRoute> results;
            for (auto i:net_ids) {
                if (elite.genes[i]) results.push_back(entry(elite.genes[i]).route);
                else results.push_back({jobs[i].name,{},{},{0,0,-1},false});
            }
            return results;
        }
        // A stale or empty history must use the same independent starts
        // as a cold search, including all the local repair slots.
        if (unbound.size()==jobs.size()) witness.reset();
        const bool escape=grid.physical_rows && grid.levels>3 && escape_mode()==EscapeMode::Explore;
        if (effort==n7::RouteEffort::Shorten || effort==n7::RouteEffort::Refine) {
            if (!witness || !unbound.empty() || witness->fitness<2 || !shorten(*witness,effort==n7::RouteEffort::Refine)) return {};
            std::vector<NetRoute> routes;
            for (auto i:net_ids) routes.push_back(entry(witness->genes[i]).route);
            return routes;
        }
        std::optional<Candidate> negotiated;
        if (effort==n7::RouteEffort::Compete && !grid.expired()) {
            auto trial=grid;
            trial.deadline=std::min(grid.deadline,Config::Clock::now()+std::chrono::milliseconds(160));
            auto forest=pathfinder(std::move(trial),jobs,master_seed,NegotiationMode::Donor);
            if (!forest.empty() && !grid.expired()) {
                auto member=transfer_forest(forest,nullptr);
                const auto inherited=std::count_if(member.genes.begin(),member.genes.end(),[](auto x){return x!=0;});
                if (inherited) negotiated=std::move(member);
                search_log("global-seed jobs=",jobs.size()," inherited=",inherited);
            }
        }
        const bool exchange=grid.physical_rows>=4 && grid.devices_layout &&
                            !exhausted && !local && effort!=n7::RouteEffort::Compete;
        const auto begin=Config::Clock::now();
        if (exchange && witness && !unbound.empty() && begin<grid.deadline && (deep || unbound.size()>=2)) {
            auto candidate=*witness;
            reroute(candidate);
            if (candidate.fitness<2 && candidate.fitness>=witness->fitness)
                exchange_trees(candidate,std::min(grid.deadline,begin+std::chrono::milliseconds(deep ? 7500:2800)));
            if (candidate.fitness>witness->fitness) witness=std::move(candidate);
        }
        const unsigned threads=route_threads(population_size);
        auto population=evaluate(0,population_size,threads,[&](Population& worker,size_t slot) {
            if (negotiated && slot%4==3) {
                auto member=*negotiated;
                worker.reroute(member);
                return member;
            }
            if (escape && local && witness && slot>=2 && slot%4==2 && !unbound.empty())
                return worker.reopen_exits(*witness,unbound[(slot/4)%unbound.size()]);
            if (local && witness && slot>=2 && !unbound.empty())
                return worker.reopen_landing(*witness,unbound[(slot-2)%unbound.size()],(slot-2)/unbound.size());
            if (witness && 2*slot<population_size) {
                auto member=*witness;
                worker.reroute(member);
                return member;
            }
            Candidate member{std::vector<size_t>(jobs.size())};
            worker.reroute(member);
            return member;
        });
        if (negotiated) population.push_back(std::move(*negotiated));
        if (witness) population.push_back(std::move(*witness));

        // No completed seed and no reusable tree: report each job as open.
        if (population.empty()) population.push_back({std::vector<size_t>(jobs.size())});
        // An exploration probe with over a third of its nets still open in
        // *every* seed gets an order restart before spending effort on children.
        // The full screen and exhausted-budget contracts retain their budgets.
        const bool poor_probe=grid.physical_rows && !exhausted && effort==n7::RouteEffort::Explore &&
            std::all_of(population.begin(),population.end(),[](const Candidate& c){
                return 3*size_t(std::count(c.genes.begin(),c.genes.end(),0))>c.genes.size();
            });
        double mutation_probability=0.1;
        int plateau=0;
        double previous_best=0;
        for (int generation=1;generation<=max_generations && !poor_probe && !grid.expired();++generation) {
            if (!probe) search_log("Generation ",generation);
            std::vector<double> cumulative;
            double sum=0;
            for (const auto& member:population) cumulative.push_back(sum+=member.fitness);
            auto offspring=evaluate(generation,population_size,threads,[&](Population& worker,size_t slot) {
                if (escape && slot%4==2) {
                    const auto& elite=population.front();
                    std::vector<size_t> missing;
                    for (auto i:net_ids) if (!elite.genes[i]) missing.push_back(i);
                    if (!missing.empty())
                        return worker.reopen_exits(elite,missing[(generation-1+slot/4)%missing.size()]);
                }
                auto select=[&]() -> const Candidate& {
                    auto it=std::lower_bound(cumulative.begin(),cumulative.end(),worker.uniform()*sum);
                    return population[static_cast<size_t>(it-cumulative.begin())];
                };
                const auto& p=select();
                const auto& q=select();
                if (worker.grid.physical_rows && worker.roll(1))
                    return worker.insert_missing(p.fitness>q.fitness ? p:q);
                Region lo{0,0,grid.last+1,18*(grid.top+1)},hi=lo;
                if (worker.roll(1)) lo.x1=hi.x0=worker.roll(grid.last+1);
                else lo.y1=hi.y0=worker.roll(grid.top+1)*18;
                auto member=worker.child(p,lo,q,hi);
                worker.mutate(member,mutation_probability);
                return member;
            });
            if (offspring.empty()) break;
            population.insert(population.end(),std::make_move_iterator(offspring.begin()),
                              std::make_move_iterator(offspring.end()));
            std::stable_sort(population.begin(),population.end(),
                             [](const Candidate& a,const Candidate& b){return a.fitness>b.fitness;});
            population.resize(std::min(population.size(),population_size));
            double average=0;
            for (const auto& c:population) average+=c.fitness;
            average/=population.size();
            const double best=population.front().fitness;
            if (!probe) search_log("Best fitness: ",best,", Average fitness: ",average);
            plateau=best>previous_best ? 0 : plateau+1;
            previous_best=best;
            if (deep && !exhausted && plateau>=8) break;
            if (exhausted && generation==max_generations && offspring.size()==population_size) *exhausted=true;
            if (((!exhausted && !deep) || std::all_of(population.front().genes.begin(),population.front().genes.end(),
                                          [](auto id){return id!=0;})) &&
                (best>=2 || std::abs(best-average)<1e-6)) break;
            mutation_probability=std::pow(10.0,2*(average/best-1));
        }
        if (grid.physical_rows || grid.expired()) std::stable_sort(population.begin(),population.end(),[](const Candidate& a,const Candidate& b) {return a.fitness>b.fitness;});
        if (!local && grid.physical_rows && population.front().fitness<2 && !grid.expired()) {
            // Preserve the greedy lineage (including its learned cut prices).
            // Rebuild from fresh orders only after it leaves an open/illegal tree.
            // Half the scouts give an unresolved net first access, the rest
            // shuffle without precedence. Feed the best witness into the next wave.
            const size_t scouts=std::max<size_t>(4,population_size/2);
            const int waves=deep ? 8 : effort==n7::RouteEffort::Screen ? 4 : 1;
            for (int wave=0;wave<waves && population.front().fitness<2 && !grid.expired();++wave) {
                const auto& best=population.front();
                std::vector<size_t> missing;
                for (size_t i:net_ids) if (!best.genes[i]) missing.push_back(i);
                auto fresh=evaluate(max_generations+1+wave,scouts,threads,[&](Population& worker,size_t slot) {
                    Candidate member{std::vector<size_t>(jobs.size())};
                    const auto policy=recovery_order(slot,wave,missing);
                    worker.reroute(member,policy);
                    return member;
                });
                if (fresh.empty()) break;
                population.insert(population.end(),std::make_move_iterator(fresh.begin()),std::make_move_iterator(fresh.end()));
                std::stable_sort(population.begin(),population.end(),[](const Candidate& a,const Candidate& b){return a.fitness>b.fitness;});
                population.resize(std::min(population_size,population.size()));
                if (population.front().fitness<2)
                    combine_trees(population.front(),jobs.size()*(deep ? 32 : 8));
                if (population.front().fitness>=2)
                    search_log("net-order recovery closed jobs=",jobs.size()," wave=",wave+1);
            }
        }
        if (!local && grid.physical_rows && population.front().fitness<2) finish_pairs(population);
        if (grid.physical_rows && population.front().fitness<2 && !grid.expired())
            if (const char* mode=std::getenv("STDGEN_JOINT_RELEASE");mode && std::string_view(mode)=="1")
                finish_release(population);
        if (grid.physical_rows)
            search_log("incremental-cuts intercepts=",cut_intercepts," directed_rips=",cut_rips,
                       " tree_retries=",tree_retries," held_swaps=",held_swaps," joint_calls=",joint_calls,
                       " joint_trials=",joint_trials," joint_commits=",joint_commits,
                       " price_updates=",cut_history.updates);
        if (grid.physical_rows && grid.failures) {
            std::map<Node,unsigned> site_rips;
            unsigned peak_site=0,peak_directed=0;
            for (const auto& [key,count]:cut_hotspots) {
                auto& total=site_rips[std::get<2>(key)];
                total+=count;peak_site=std::max(peak_site,total);
                peak_directed=std::max(peak_directed,count);
            }
            search_log("cut-rip-peaks site=",peak_site," directed=",peak_directed);
            std::vector<std::pair<unsigned,std::tuple<size_t,size_t,Node>>> hotspots;
            for (auto [key,count]:cut_hotspots) hotspots.push_back({count,key});
            std::sort(hotspots.rbegin(),hotspots.rend());
            for (size_t i=0;i<std::min<size_t>(5,hotspots.size());++i) {
                auto [request,owner,n]=hotspots[i].second;
                search_log("cut-rip-site request=",jobs[request].name," owner=",jobs[owner].name,
                           " layer=",(n.z==2 ? "VIA0":"M0")," x_nm=",n7::x(n.col)/2.," y_nm=",n7::y(n.track)/2.,
                           " count=",hotspots[i].first);
            }
            const auto& best=population.front();
            search_log("targeted-rip owners=",targeted_rips);
            for (size_t net:net_ids) {
                int sealed=0;
                for (const auto& group:jobs[net].contacts) {
                    bool open=false;
                    for (Node a:group) {
                        bool blocked=false;
                        for (size_t other:net_ids) if (other!=net && best.genes[other])
                            blocked|=Tracks::has(entry(best.genes[other]).keepout,landing(a));
                        if (!blocked) {open=true;break;}
                    }
                    sealed+=!open;
                }
                search_log("landing-snapshot net=",jobs[net].name," connected=",bool(best.genes[net]),
                           " sealed_groups=",sealed," groups=",jobs[net].contacts.size());
            }
        }
        if (conflict) describe_conflicts(population.front(),*conflict);
        std::vector<NetRoute> result;
        for (auto i:net_ids) {
            const auto id=population.front().genes[i];
            if (id) result.push_back(entry(id).route);
            else {
                result.push_back({jobs[i].name,{},{},{0,0,-1},false});
                if (grid.diagnostics) {
                    auto& f=grid.diagnostics->nets[jobs[i].name];
                    for (const auto& group:jobs[i].contacts) for (Node n:group) {
                        f.include(n);
                        for (size_t other:net_ids) if (auto gene=population.front().genes[other])
                            if (Tracks::has(entry(gene).keepout,landing(n))) f.blockers.insert(other);
                    }
                }
            }
        }
        if (grid.physical_rows && grid.devices_layout) {
            size_t connected=std::count_if(result.begin(),result.end(),[](const NetRoute& net){return net.connected;});
            for (int r=0;r<grid.physical_rows;++r) {
                auto row=n7::row_view(*grid.devices_layout,r);
                auto nets=n7::device_access(result,r);
                std::vector<const NetRoute*> owners;
                for (const auto& net:nets) owners.push_back(&net);
                std::vector<n7::CutSite> witness;
                auto plan=n7::native_cuts(owners,n7::width(row),&witness);
                if (plan.violations && grid.diagnostics) {
                    grid.diagnostics->invalid_cut_rows.insert(r);
                    for (auto site:witness) {
                        auto& failure=grid.diagnostics->nets[owners.at(site.owner)->name];
                        failure.include({site.col,n7::global_track(r,site.track),site.via ? 2 : 1});
                    }
                }
                search_log("population-row row=",r," connected=",connected," jobs=",jobs.size(),
                           " contacts_clear=",n7::contacts_clear(row,nets)," native_cuts=",!plan.violations);
                if (grid.failures && connected==jobs.size()) {
                    CutRows rows(grid.physical_rows);
                    for (size_t i:net_ids) record_cut_route(rows,result[i],i);
                    for (const auto& [t,axis]:rows[r]) for (const auto& [c,site]:axis)
                        search_log("cut-site row=",r," track=",t," col=",c," via=",site.via," net=",jobs[site.owner].name);
                }
            }
        }
        return result;
    }
};
} // namespace

std::vector<NetRoute> run_population(Tracks grid, std::vector<Job> jobs, unsigned long seed,
                                     bool probe, bool* exhausted,n7::RouteEffort effort,placement::RouteConflict* conflict,const std::vector<NetRoute>* prior) {
    if (conflict) *conflict={};
    Population population(std::move(grid),jobs,seed);
    return population.run(probe,exhausted,effort,conflict,prior);
}

std::vector<NetRoute> search_routes(const Cell& cell,const Placement& placement,bool probe,unsigned variant,const std::vector<Job>* assigned,Config::Clock::time_point deadline) {
    if (placement.width<0 || placement.width>(std::numeric_limits<int>::max()-2*n7::pitch)/(n7::pitch/2))
        throw std::overflow_error("routing grid dimensions outside supported range");
    auto seed=static_cast<unsigned long>(std::chrono::system_clock::now().time_since_epoch().count());
    if (const char* replay=std::getenv("STDGEN_SEED")) {
        std::string token(replay);
        if (token.empty() || token.find_first_not_of("0123456789")!=std::string::npos)
            throw std::runtime_error("STDGEN_SEED must be an unsigned integer");
        seed=std::stoul(token);
    }
    seed+=variant;
    if (!probe) search_log("GA seed: ",seed);
    Tracks tracks(n7::last_column(placement),1);
    tracks.deadline=deadline;
    tracks.m2_jumps=placement.m2_jumps;
    tracks.jump_track=placement.jump_track;
    tracks.bridge=placement.md_bridge;
    tracks.plan_contacts=placement.plan_contacts;
    return run_population(std::move(tracks),assigned ? *assigned : build_jobs(cell,placement),seed,probe);
}

} // namespace stdgen::routing_detail
