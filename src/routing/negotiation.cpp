#include "routing/contention.hpp"
#include "routing/detail.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include "search_log.hpp"
#include <algorithm>
#include <numeric>
#include <random>
#include <set>

namespace stdgen::routing_detail {
NegotiatedRoute::NegotiatedRoute(NetRoute path,const Tracks& grid):route(std::move(path)) {
    std::set<Node> vertices;
    for (const auto& [a,b]:route->edges)
        for (Point p:{a,b}) vertices.insert({p.col,p.y/18,p.z});
    used.assign(vertices.begin(),vertices.end());
    for (Node n:used) {
        keepout.push_back(grid.index(n));
        const auto& halo=grid.halo(n,n7::NetRelation::Different);
        keepout.insert(keepout.end(),halo.begin(),halo.end());
    }
    std::sort(keepout.begin(),keepout.end());
    keepout.erase(std::unique(keepout.begin(),keepout.end()),keepout.end());
}

void NegotiatedRoute::account(NegotiationCosts& costs,int change) const {
    for (size_t i:keepout) costs.demand[i]+=change;
}

Congestion::Congestion(const Tracks& grid,const NegotiationCosts& costs,const std::vector<NegotiatedRoute>& routes)
    :neighbors(routes.size()) {
    for (size_t i=0;i<routes.size();++i) {
        for (Node n:routes[i].used) {
            auto k=grid.index(n);
            if (costs.demand[k]<2) continue;
            sites.insert(n);
            for (size_t j=0;j<routes.size();++j) {
                const auto& halo=routes[j].keepout;
                if (i!=j && std::binary_search(halo.begin(),halo.end(),k)) {
                    neighbors[i].insert(j);
                    neighbors[j].insert(i);
                }
            }
        }
    }
    for (size_t i=0;i<routes.size();++i) {
        missing+=!routes[i].route;
        if (!routes[i].route || !neighbors[i].empty()) active.push_back(i);
        pairs+=neighbors[i].size();
    }
    pairs/=2;
}

// Retain a conflict-free partial result for callers comparing the number
// of unrouted nets. Missing and temporarily colliding routes are distinct.
std::vector<size_t> Congestion::compatible(const std::vector<NegotiatedRoute>& routes) const {
    auto edges=neighbors;
    std::vector<bool> drop(routes.size());
    for (;;) {
        auto it=std::max_element(edges.begin(),edges.end(),[](const auto& a,const auto& b){return a.size()<b.size();});
        if (it==edges.end() || it->empty()) break;
        size_t i=it-edges.begin();
        drop[i]=true;
        for (auto j:*it) edges[j].erase(i);
        it->clear();
    }
    std::vector<size_t> kept;
    for (size_t i=0;i<routes.size();++i) if (routes[i].route && !drop[i]) kept.push_back(i);
    return kept;
}

// Independently check actual vertices rather than trusting incremental demand
// counts. The writer's contact, access, rail and merged-metal gates follow.
void verify_negotiated_routes(const Tracks& grid,const std::vector<NetRoute>& result) {
    std::vector<Node> prior;
    for (const auto& route:result) if (route.connected) {
        std::set<Node> used;
        for (const auto& [a,b]:route.edges)
            for (Point p:{a,b}) used.insert({p.col,p.y/18,p.z});
        std::vector<Node> cuts;
        for (Node n:used) {
            if (Tracks::has(grid.blocked,grid.index(n)) || Tracks::has(grid.occupied,grid.index(n)))
                throw std::logic_error("negotiated route intersects a fixed obstacle");
            for (Node other:prior) if (n.z==other.z && grid.geometry_conflict(n,other,n7::NetRelation::Different))
                throw std::logic_error("foreign geometry conflict after negotiation");
            if (n.z>0 && n.z%2==0) {
                for (Node cut:cuts) if (n.z==cut.z && grid.geometry_conflict(n,cut,n7::NetRelation::Same))
                    throw std::logic_error("same-net cut conflict after negotiation");
                cuts.push_back(n);
            }
        }
        prior.insert(prior.end(),used.begin(),used.end());
    }
}

static std::vector<NetRoute> negotiate(Tracks grid,const std::vector<Job>& jobs,unsigned seed,
                                       NegotiationMode mode,std::optional<long long>* forecast) {
    const bool donor=mode==NegotiationMode::Donor;
    const unsigned max_rounds=donor ? 8:64;
    // Native donors must respect compulsory landings before they can
    // contribute to a population. Replay rechecks the entire forest.
    CutRows compulsory(grid.physical_rows);
    std::map<Node,size_t> anchors;
    unsigned checks=0;
    const int width=n7::x(grid.last)+n7::pitch;
    if (donor) {
        if (!grid.devices_layout || grid.expired()) return {};
        grid.contacts.initialize(*grid.devices_layout,grid.physical_rows,grid.deadline);
        anchors=compulsory_anchors(jobs);
        for (auto [n,i]:anchors) record_cut_node(compulsory,n,i);
    }
    const bool trace=std::getenv("STDGEN_TRACE_PATHFINDER")!=nullptr;
    const size_t count=jobs.size();
    NegotiationCosts costs(grid.node_count());
    grid.negotiation=&costs;
    std::vector<NegotiatedRoute> routes(count);
    std::vector<NetRoute> best;
    for (const auto& job:jobs) {
        best.push_back({job.name,{},{},{0,0,-1},false});
        for (const auto& group:job.contacts) for (Node n:group)
            Tracks::mark(grid.devices,grid.index({n.col,n.track,0}));
    }
    std::mt19937 rng(seed);
    std::vector<size_t> active(count);
    std::iota(active.begin(),active.end(),0);
    size_t best_kept=0;
    int best_penalty=std::numeric_limits<int>::max();
    for (unsigned round=1;round<=max_rounds && !active.empty() && !grid.expired();++round) {
        costs.present=round==1 ? 0 : 2*(round-1);
        std::shuffle(active.begin(),active.end(),rng);
        size_t rerouted=0;
        for (size_t i:active) {
            if (grid.expired()) break;
            auto& slot=routes[i];
            slot.account(costs,-1);
            std::vector<size_t> links(jobs[i].spanning_tree.size());
            std::iota(links.begin(),links.end(),0);
            std::shuffle(links.begin(),links.end(),rng);
            std::optional<NetRoute> next;
            if (donor) {
                auto trial=grid;
                for (auto [n,owner]:anchors) if (owner!=i) trial.mark_keepout(trial.blocked,n);
                BranchCutCheck check{compulsory,int(i),width,checks,{},0,nullptr};
                next=route_job(trial,jobs[i],links,&check);
            } else next=route_job(grid,jobs[i],links);
            // If a branch search fails, keep its previous tentative route.
            if (next) slot=NegotiatedRoute(std::move(*next),grid);
            slot.account(costs,1);
            ++rerouted;
        }
        Congestion congestion(grid,costs,routes);
        auto kept=congestion.compatible(routes);
        int bad_rows=0;
        if (donor) {
            if (grid.expired()) break;
            auto rows=compulsory;
            for (auto i:kept) record_cut_route(rows,*routes[i].route,i);
            std::set<size_t> retry(congestion.active.begin(),congestion.active.end());
            // Charge only changeable sites from each row's incompatible
            // set. A mandatory contact cannot move during rerouting.
            for (int r=0;r<grid.physical_rows;++r) {
                auto witness=row_witness(rows[r],r,width);
                if (witness.empty()) continue;
                ++bad_rows;
                for (auto [owner,n]:witness) {
                    if (owner<0 || size_t(owner)>=count || anchors.count(n)) continue;
                    costs.history[grid.index(n)]+=3;
                    retry.insert(owner);
                }
            }
            if (forecast) {
                // Relative costs for an absent tree, an incompatible cut
                // row, a competing pair and a single contested site.
                if (!grid.expired())
                    *forecast=100LL*congestion.missing+20LL*bad_rows+
                              10LL*congestion.pairs+congestion.sites.size();
                return {};
            }
            congestion.active.assign(retry.begin(),retry.end());
        }
        const int penalty=4*int(count-kept.size())+bad_rows;
        if (donor ? penalty<best_penalty : kept.size()>best_kept) {
            best_penalty=penalty;
            for (size_t i=0;i<count;++i) best[i]={jobs[i].name,{},{},{0,0,-1},false};
            for (size_t i:kept) best[i]=*routes[i].route;
            best_kept=kept.size();
        }
        if (trace) {
            std::ostringstream line;
            line<<"pf-round round="<<round<<" rerouted="<<rerouted<<" missing="<<congestion.missing
                     <<" pairs="<<congestion.pairs<<" sites="<<congestion.sites.size()<<" legal_open="<<count-kept.size()
                     <<" absent=";
            for (auto i:congestion.active) if (!routes[i].route) line<<jobs[i].name<<',';
            line<<" edges=";
            for (auto i:congestion.active) for (auto j:congestion.neighbors[i]) if (j>i)
                line<<jobs[i].name<<':'<<jobs[j].name<<',';
            line<<" locations=";
            for (auto n:congestion.sites) line<<n.col<<':'<<n.track<<':'<<n.z<<',';
            search_log(line.str());
        }
        for (Node n:congestion.sites) ++costs.history[grid.index(n)];
        active=std::move(congestion.active);
    }
    if (!donor) verify_negotiated_routes(grid,best);
    return best;
}

std::vector<NetRoute> pathfinder(Tracks grid,const std::vector<Job>& jobs,unsigned seed,NegotiationMode mode) {
    return negotiate(std::move(grid),jobs,seed,mode,nullptr);
}
}

namespace stdgen::n7 {
std::optional<std::chrono::milliseconds> contention_budget(
        const Placement& p,const Config& cfg,const RowRouteInputs& inputs,
        Config::Clock::time_point until,const std::atomic<bool>* cancel) {
    using namespace std::chrono_literals;
    using namespace routing_detail;
    const auto& jobs=row_jobs(inputs);
    if (jobs.empty() || Config::Clock::now()>=until) return {};
    auto grid=row_grid(p,cfg,inputs);
    grid.deadline=until;
    grid.cancel=cancel;
    std::optional<long long> cost;
    negotiate(std::move(grid),jobs,1,NegotiationMode::Donor,&cost);
    if (!cost) return {};
    // Preserve time for a full population at light load. Under heavy
    // contention probe more placements, still allowing Deep on near misses.
    const auto n=static_cast<long long>(jobs.size());
    const auto ms=*cost<20*n ? 2400:std::max(300LL,10000*n / *cost);
    search_log("screen forecast=",*cost," jobs=",n," ms=",ms);
    return std::chrono::milliseconds(ms);
}
}
