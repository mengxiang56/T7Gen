#include "routing/detail.hpp"
#include "tech/tsmc7/access.hpp"
#include "tech/tsmc7/gate_coloring.hpp"
#include <algorithm>
#include <limits>
#include <numeric>
#include <ext/pb_ds/priority_queue.hpp>

namespace stdgen::routing_detail {

namespace {
struct Frontier {
    Node site;
    std::int64_t rank, cost;
};
struct Later {
    bool operator()(const Frontier& a,const Frontier& b) const {
        if (a.rank!=b.rank) return a.rank>b.rank;
        return a.cost<b.cost;
    }
};

// In single-row search, each point is visited on its first enqueue.
// The pairing heap prefers higher g for equal f.
template<class Goal,class Estimate>
std::optional<std::vector<Node>> shortest(const Tracks& tracks,const Access& starts,
                                          Goal goal,Estimate estimate,const std::set<Node>& in_use) {
    std::vector<Node> parent(tracks.node_count(),Node{0,0,-1});
    __gnu_pbds::priority_queue<Frontier,Later,__gnu_pbds::pairing_heap_tag> queue;
    std::vector<std::int64_t> best_cost;
    if (tracks.physical_rows) best_cost.assign(parent.size(),std::numeric_limits<std::int64_t>::max());
    for (Node a:starts) {
        const auto initial=tracks.negotiation && !in_use.count(a) ? tracks.negotiation->price(tracks.index(a),1) : 0;
        if (!best_cost.empty()) best_cost[tracks.index(a)]=initial;
        parent[tracks.index(a)]=a;
        queue.push({a,initial+estimate(a),initial});
    }
    while (!queue.empty()) {
        if (tracks.expired()) return std::nullopt;
        auto [a,rank,cost]=queue.top(); queue.pop();
        if (!best_cost.empty() && cost!=best_cost[tracks.index(a)]) continue;
        if (Tracks::has(tracks.blocked,tracks.index(a)) || Tracks::has(tracks.occupied,tracks.index(a))) continue;
        const bool reached=goal(a);
        // A z=0 leaf can only land at a source or a reached target.
        if (a.z==0 && (reached || parent[tracks.index(a)]==a) && !tracks.contacts.allows(a)) continue;
        if (reached) {
            std::vector<Node> path{a};
            for (;;) {
                Node prev=parent[tracks.index(a)];
                if (prev==a) break;
                path.push_back(prev);
                a=prev;
            }
            std::reverse(path.begin(),path.end());
            return path;
        }
        for (Node b:tracks.neighbors(a)) {
            Node& prev=parent[tracks.index(b)];
            const auto index=tracks.index(b);
            if (Tracks::has(tracks.occupied,index)) continue;
            const bool reused=in_use.count(b);
            const int base=distance(a,b);
            auto next=cost;
            if (tracks.negotiation) {
                // A layer change visits a cut as well as the destination metal.
                const bool via=std::abs(a.z-b.z)==2;
                if (!reused) next+=tracks.negotiation->price(index,via ? 1 : base);
                if (via) {
                    Node cut{a.col,a.track,(a.z+b.z)/2};
                    if (!in_use.count(cut)) next+=tracks.negotiation->price(tracks.index(cut),base-1);
                }
            } else if (!reused) next+=base;
            if (!best_cost.empty()) {
                if (tracks.landing_cost && !reused && b.z==1) next+=(*tracks.landing_cost)[index/tracks.levels];
                if (tracks.cut_prices && !reused) {
                    next+=(*tracks.cut_prices)[index];
                    if (tracks.owner_prices) next+=(*tracks.owner_prices)[index];
                    if (std::abs(a.z-b.z)==2) {
                        Node hole{a.col,a.track,(a.z+b.z)/2};
                        if (hole.z==2 && !in_use.count(hole)) {
                            auto k=tracks.index(hole);
                            next+=(*tracks.cut_prices)[k];
                            if (tracks.owner_prices) next+=(*tracks.owner_prices)[k];
                        }
                    }
                }
                if (next>=best_cost[index]) continue;
                best_cost[index]=next;
            } else if (prev.z!=-1) continue;
            prev=a;
            queue.push({b,next+estimate(b),next});
        }
    }
    return std::nullopt;
}

using Edge = std::pair<Node,Node>;

bool required_m0(const Job& job,Node n) {
    if (n.z!=1) return false;
    return std::any_of(job.contacts.begin(),job.contacts.end(),[&](const Access& group) {
        return group.size()==1 && group.front().col==n.col && group.front().track==n.track;
    });
}
} // namespace

struct ContactRows::Rules {
    struct Row {
        n7::GateContext gates;
        int last,bridge;
        bool planned;
        std::map<n7::GateSites,bool> colors;
        n7::GateSites preferred_vg;
    };
    std::vector<Row> rows;
    std::chrono::steady_clock::time_point deadline;
    bool rails_valid=true;
};

void ContactRows::detach_cache() {
    if (rules) rules=std::make_shared<Rules>(*rules);
}

void ContactRows::initialize(const Placement& placement,int rows,std::chrono::steady_clock::time_point deadline) {
    rules=std::make_shared<Rules>();
    rules->deadline=deadline;
    sites.assign(rows,std::make_shared<Sites>(n7::last_column(placement)+1));
    for (int r=0;r<rows;++r) {
        auto row=n7::row_view(placement,r);
        rules->rows.push_back({n7::GateContext(row),n7::last_column(row),row.md_bridge,row.plan_contacts,{},{}});
        rules->rails_valid &= rules->rows.back().gates.valid({});
    }
}

namespace {
n7::GateVia signal_via(std::pair<int,int> p) {
    return {n7::x(p.first),n7::y(p.second),16,16};
}

// Pick the family once. VD needs two masks in the cell, while VG needs
// two masks independently in every GateContext abutment scenario.
bool contact_families(const n7::GateContext& ctx,n7::GateSites sites,std::pair<int,int> added,
                      n7::GateSites& preferred_vg,std::chrono::steady_clock::time_point deadline) {
    n7::GateSites vg;
    std::vector<n7::GateVia> vd;
    auto prefers_vg=[&](auto site){return std::binary_search(preferred_vg.begin(),preferred_vg.end(),site);};
    // Any subset of the last successful VG assignment is still seam-safe.
    for (auto site:sites) if (!prefers_vg(site)) vd.push_back(signal_via(site));
    if (n7::vg_bipartite(vd)) return true;
    vd.clear();
    auto distance=[&](auto p){return std::abs(p.first-added.first)+std::abs(p.second-added.second);};
    std::stable_sort(sites.begin(),sites.end(),[&](auto a,auto b){return distance(a)<distance(b);});
    auto search=[&](auto&& self,size_t i)->bool {
        if (i==sites.size()) return true;
        if (std::chrono::steady_clock::now()>=deadline) return false;
        const auto site=sites[i];
        for (bool use_vg:{prefers_vg(site),!prefers_vg(site)}) {
            if (use_vg) {
                vg.push_back(site);
                if (ctx.valid(vg) && self(self,i+1)) return true;
                vg.pop_back();
            } else {
                vd.push_back(signal_via(site));
                if (n7::vg_bipartite(vd) && self(self,i+1)) return true;
                vd.pop_back();
            }
        }
        return false;
    };
    if (!search(search,0)) return false;
    std::sort(vg.begin(),vg.end());
    preferred_vg=std::move(vg);
    return true;
}
}

bool ContactRows::allows(Node n) const {
    if (!rules) return true;
    if (!rules->rails_valid) return false;
    const int r=n.track/12,t=n7::local_track(n.track);
    auto& row=rules->rows[r];
    const auto& selected=*sites[r];
    const auto site=std::make_pair(n.col,t);
    if (n.col<0 || n.col>=int(selected.size())) return false;
    const auto& column=selected[n.col];
    if (std::binary_search(column.begin(),column.end(),t)) return true;
    if (row.planned && (t==4 || t==6)) {
        if (n.col>row.last) return false;
        NetRoute local{};
        for (int c=0;c<=row.last;++c) for (int track:selected[c])
            if (track==4 || track==6) local.terminals.push_back({0,18*track,0,c});
        local.terminals.push_back({0,18*t,0,n.col});
        if (n7::contact_window({&local},row.last,row.bridge).conflicts) return false;
    }
    // With at most one signal neighbor, one VD mask is always available.
    // No rail or seam can constrain that family. Four column steps already
    // put two signal squares beyond the largest signal-signal edge.
    int neighbors=0;
    for (int c=std::max(0,n.col-3);c<=std::min(int(selected.size())-1,n.col+3) && neighbors<2;++c)
        for (int track:selected[c]) neighbors+=n7::vg_edge(signal_via({c,track}),signal_via(site));
    if (neighbors>=2) {
        n7::GateSites key;
        for (int c=0;c<int(selected.size());++c) for (int track:selected[c]) key.emplace_back(c,track);
        key.insert(std::lower_bound(key.begin(),key.end(),site),site);
        if (row.colors.size()>=16384) row.colors.clear();
        auto [it,fresh]=row.colors.try_emplace(key,false);
        if (fresh) it->second=contact_families(row.gates,key,site,row.preferred_vg,rules->deadline);
        if (!it->second) return false;
    }
    return true;
}

void ContactRows::record(Node n) {
    if (!rules) return;
    auto& row=sites[n.track/12];
    const int t=n7::local_track(n.track);
    if (!row.unique()) row=std::make_shared<Sites>(*row);
    auto& column=row->at(n.col);
    auto pos=std::lower_bound(column.begin(),column.end(),t);
    if (pos==column.end() || *pos!=t) column.insert(pos,t);
}

bool ContactRows::add(Node n) {
    if (!allows(n)) return false;
    record(n);
    return true;
}

void ContactRows::record(const NetRoute& net) {
    if (rules) for (auto pt:net.terminals) record(Node{pt.col,pt.y/18,0});
}

const std::vector<int>* CutHistory::for_owner(size_t net) const {
    auto it=owner_cost.find(net);
    return it==owner_cost.end() ? nullptr:&it->second;
}

void CutHistory::contest(const Tracks& grid,size_t owner,Node n) {
    auto& price=owner_cost[owner];
    if (price.empty()) price.resize(prices.size());
    auto& value=price[grid.index(n)];
    value=std::min(512,value+8);
}

void CutHistory::learn(const Tracks& grid,const CutWitness& conflict) {
    std::set<Node> sites;
    for (const auto& entry:conflict) sites.insert(entry.second);
    for (Node site:sites) hit(grid.index(site));
}

void CutHistory::hit(size_t index) {
    if (journal) journal->push_back(index);
    unsigned n=++hits[index];
    if ((n&(n-1))==0) {prices[index]+=3;++updates;}
}

PairWindows::Action PairWindows::observe(size_t a,size_t b,Node n) {
    auto& windows=pairs[std::minmax(a,b)];
    for (auto& w:windows) if (w.center.track==n.track && std::abs(w.center.col-n.col)<=2) {
        ++w.visits;
        return w.visits==2 || w.visits%8==0 ? Action::Joint:Action::Hold;
    }
    windows.push_back({n,1});return Action::Single;
}

void record_cut_node(CutRows& rows,Node n,int owner) {
    if (n.z!=1 && n.z!=2) return;
    n7::add_site(rows.at(n.track/12),{n.col,n7::local_track(n.track),owner,n.z==2});
}
void record_cut_route(CutRows& rows,const NetRoute& net,int owner) {
    if (rows.empty()) return;
    for (const auto& [a,b]:net.edges)
        for (auto p:{a,b}) record_cut_node(rows,{p.col,p.y/18,p.z},owner);
}
CutWitness row_witness(const n7::CutRow& row,int r,int width) {
    CutWitness out;
    for (auto site:n7::cut_conflict(row,width))
        out.push_back({site.owner,{site.col,n7::global_track(r,site.track),site.via ? 2:1}});
    return out;
}
// Prefer a specific movable hole to banning a whole M0 landing.
std::optional<std::pair<int,Node>> cut_victim(const CutWitness& witness,size_t failed,
        const std::vector<size_t>& genes,const std::set<size_t>& repaired,const std::vector<Job>& jobs) {
    for (int level:{2,1}) for (auto entry:witness) {
        auto [owner,node]=entry;
        if (node.z==level && size_t(owner)!=failed && genes.at(owner) && !repaired.count(owner) && !required_m0(jobs.at(owner),node))
            return entry;
    }
    return std::nullopt;
}

// Each physical terminal is a set of equivalent z=0 landing sites. Upon
// connecting two sets, retain both sets AND the completed metal as future
// branch points. A diffusion or gate can acquire more than one contact
// without an unnecessary metal wire.
namespace {
std::optional<NetRoute> route_tree(const Tracks& tracks,const Job& job,
        const std::vector<size_t>& link_order,BranchCutCheck* check,std::optional<size_t> first,
        std::optional<size_t>& retry_group) {
    struct Component {
        Access sites;
        std::set<Node> members;
        bool virtual_pin=false;
        void add(Node a) {
            if (members.insert(a).second) sites.push_back(a);
        }
    };
    std::vector<Component> groups;
    for (const auto& access:job.contacts) {
        Component group;
        for (Node a:access)
            group.add({a.col,a.track,0});
        if (group.sites.empty()) return std::nullopt;
        groups.push_back(std::move(group));
    }
    if (job.external) groups.push_back({{job.virtual_site},{},true});
    std::vector<std::size_t> parent(groups.size());
    std::iota(parent.begin(),parent.end(),0);
    std::set<Node> terminals,in_use;
    std::set<Edge> edges;
    Point port{0,0,-1};
    std::vector<std::vector<Point>> branches;
    auto add_edge=[&](Node a,Node b){edges.emplace(std::min(a,b),std::max(a,b));};
    std::optional<Tracks> own_cuts;
    std::set<Node> holes;
    if (tracks.physical_rows) own_cuts.emplace(tracks);
    CutRows prefix=check ? check->occupied : CutRows{};
    const bool dynamic=own_cuts && job.contacts.size()>=2;
    bool commit_failed=false;
    auto connect=[&](size_t i,size_t j,size_t link) {
        if (check) {check->blockers.clear();check->failed_link=link;}
        auto src=parent[i],dst=parent[j];
        if (!dynamic && (groups[src].virtual_pin ||
            (!groups[dst].virtual_pin && groups[src].sites.size()<groups[dst].sites.size())))
            std::swap(src,dst);
        auto& source=groups[src]; auto& target=groups[dst];
        const bool to_port=target.virtual_pin;
        auto goal=[&](Node a){return to_port ? a.z==3 : target.members.count(a)!=0;};
        long long x=0,y=0,z=0;
        for (Node b:target.sites) {x+=b.col; y+=b.track; z+=level(b);}
        const int count=static_cast<int>(target.sites.size());
        const int center_x=static_cast<int>(x/count),center_y=static_cast<int>(y/count),center_z=static_cast<int>(z/count);
        auto estimate=[&](Node a) {
            if (!to_port && target.members.count(a)) return 0;
            return std::abs(a.col-center_x)+3*std::abs(a.track-center_y)+5*std::abs(level(a)-center_z);
        };
        std::optional<std::vector<Node>> path;
        std::optional<std::pair<Node,Node>> observed_pair;
        if (!own_cuts) path=shortest(tracks,source.sites,goal,estimate,in_use);
        else {
            // A short crossing can put its ascent and descent on cuts
            // that cannot coexist. Try excluding either landing in this
            // branch, while preserving cuts already used by its tree.
            std::vector<std::set<Node>> exclusions(1);
            std::set<std::set<Node>> visited{{}};
            for (size_t i=0;i<exclusions.size() && i<32 && !tracks.expired();++i) {
                Tracks trial=*own_cuts;
                for (auto n:exclusions[i]) Tracks::mark(trial.blocked,trial.index(n));
                path=shortest(trial,source.sites,goal,estimate,in_use);
                if (!path) continue;
                // Coincident equivalent endpoints still need a printed M0 pad
                // in the edge list used for occupancy and cut legalization.
                if (path->size()==1 && path->front().z==0) {
                    Node pad=path->front();pad.z=1;
                    if (Tracks::has(trial.blocked,trial.index(pad)) || Tracks::has(trial.occupied,trial.index(pad))) {
                        auto next=exclusions[i];next.insert(path->front());
                        if (visited.insert(next).second) exclusions.push_back(std::move(next));
                        path.reset();continue;
                    }
                    path->push_back(pad);
                }
                std::vector<Node> candidate_contacts;
                for (auto n:*path) if (n.z==0 && !terminals.count(n)) {
                    auto collides=[&](Node prior){return !(prior==n) && tracks.geometry_conflict(prior,n,n7::NetRelation::Same);};
                    auto other=std::find_if(candidate_contacts.begin(),candidate_contacts.end(),collides);
                    if (other!=candidate_contacts.end() || std::any_of(terminals.begin(),terminals.end(),collides)) {
                        auto next=exclusions[i];next.insert(n);
                        if (visited.insert(next).second) exclusions.push_back(std::move(next));
                        if (other!=candidate_contacts.end()) {
                            next=exclusions[i];next.insert(*other);
                            if (visited.insert(next).second) exclusions.push_back(std::move(next));
                        }
                        path.reset();break;
                    }
                    candidate_contacts.push_back(n);
                }
                if (!path) continue;
                auto contacts=own_cuts->contacts;
                for (Node n:candidate_contacts) if (!contacts.add(n)) {
                    // The two endpoints can be legal separately. Explore
                    // replacing either new endpoint, keeping the tree prefix.
                    for (Node endpoint:candidate_contacts) {
                        auto next=exclusions[i];next.insert(endpoint);
                        if (visited.insert(next).second) exclusions.push_back(std::move(next));
                        if (endpoint==n) break;
                    }
                    path.reset();break;
                }
                if (!path) continue;
                std::vector<Node> new_cuts;
                for (size_t k=1;k<path->size();++k) {
                    auto a=(*path)[k-1],b=(*path)[k];
                    if (std::abs(a.z-b.z)!=2) continue;
                    Node cut{a.col,a.track,(a.z+b.z)/2};
                    if (holes.count(cut) || std::find(new_cuts.begin(),new_cuts.end(),cut)!=new_cuts.end()) continue;
                    auto conflict=std::find_if(new_cuts.begin(),new_cuts.end(),[&](Node n){
                        return n.z==cut.z && tracks.geometry_conflict(n,cut,n7::NetRelation::Same);
                    });
                    if (conflict!=new_cuts.end()) {
                        if ((tracks.failures || tracks.diagnostics) && !observed_pair) observed_pair=std::make_pair(*conflict,cut);
                        for (auto n:{cut,*conflict}) {
                            auto next=exclusions[i];
                            next.insert(n);
                            if (visited.insert(next).second) exclusions.push_back(std::move(next));
                        }
                        path.reset();
                        break;
                    }
                    new_cuts.push_back(cut);
                }
                if (path && check) {
                    auto proposed=prefix;
                    std::set<int> touched;
                    std::vector<Node> added;
                    auto add=[&](Node n) {
                        if (n.z!=1 && n.z!=2) return;
                        record_cut_node(proposed,n,check->owner);
                        touched.insert(n.track/12);
                        added.push_back(n);
                    };
                    for (auto n:*path) add(n);
                    for (auto n:new_cuts) add(n);
                    for (int r:touched) {
                        auto conflict=row_witness(proposed[r],r,check->width);
                        if (conflict.empty()) continue;
                        ++check->intercepts;
                        if (check->history) check->history->learn(tracks,conflict);
                        for (auto [owner,n]:conflict) {
                            if (owner!=check->owner || required_m0(job,n)) continue;
                            if (std::find(added.begin(),added.end(),n)==added.end()) continue;
                            auto next=exclusions[i];next.insert(n);
                            if (visited.insert(next).second) exclusions.push_back(std::move(next));
                        }
                        check->blockers=std::move(conflict);
                        path.reset();break;
                    }
                    if (path) prefix=std::move(proposed);
                }
                if (path) {own_cuts->contacts=std::move(contacts);break;}
            }
        }
        if (!path) {
            if (tracks.diagnostics) {
                auto& f=tracks.diagnostics->nets[job.name];
                if (observed_pair) for (auto n:{observed_pair->first,observed_pair->second}) {
                    f.include(n); f.cut_rows.insert(n.track/12);
                }
                if (check) for (auto [owner,n]:check->blockers) {
                    f.include(n); f.cut_rows.insert(n.track/12);
                    if (owner!=check->owner) f.blockers.insert(owner);
                }
            }
            if (tracks.failures) tracks.failures->add(job.name,i,j,tracks.expired() ? "deadline" :
                check && !check->blockers.empty() ? "row-cut-domain" :
                observed_pair ? "same-branch-cut" : "no-path",observed_pair);
            return false;
        }
        if (to_port) {
            port=tracks.physical(path->back());
            source.add(path->back());
        } else for (Node a:target.sites) source.add(a);
        for (auto it=path->rbegin();it!=path->rend();++it) source.add(*it);
        in_use.insert(path->begin(),path->end());
        for (Node n:*path) if (n.z==0) {
            bool fresh=terminals.insert(n).second;
            if (!fresh || !own_cuts) continue;
            own_cuts->mark_keepout(own_cuts->blocked,n,n7::NetRelation::Same);
            auto k=tracks.index(n);
            own_cuts->blocked[k/64]&=~(std::uint64_t(1)<<(k%64));
        }
        auto& branch=branches.emplace_back();
        branch.push_back(tracks.physical(path->front()));
        for (std::size_t k=1;k<path->size();++k) {
            Node a=(*path)[k-1],b=(*path)[k];
            if (std::abs(a.z-b.z)<2) add_edge(a,b);
            else {
                Node via{a.col,a.track,(a.z+b.z)/2};
                if (tracks.negotiation) in_use.insert(via);
                if (own_cuts && holes.insert(via).second) {
                    if (Tracks::has(own_cuts->blocked,tracks.index(via))) {
                        if (tracks.failures) {
                            observed_pair.reset();
                            for (Node prior:holes) if (!(prior==via) && prior.z==via.z &&
                                tracks.geometry_conflict(prior,via,n7::NetRelation::Same)) {
                                observed_pair=std::make_pair(prior,via); break;
                            }
                            tracks.failures->add(job.name,i,j,"blocked-commit",observed_pair);
                        }
                        commit_failed=true;
                        return false;
                    }
                    own_cuts->mark_keepout(own_cuts->blocked,via,n7::NetRelation::Same);
                    auto index=tracks.index(via);
                    own_cuts->blocked[index/64]&=~(std::uint64_t(1)<<(index%64));
                }
                add_edge(a,via);add_edge(via,b);
                branch.push_back(tracks.physical(via));
            }
            branch.push_back(tracks.physical(b));
        }
        std::replace(parent.begin(),parent.end(),dst,src);
        return true;
    };
    if (dynamic) {
        auto legal=[&](Node n) {
            auto k=tracks.index(n);
            auto pad=tracks.index({n.col,n.track,1});
            return !Tracks::has(own_cuts->blocked,k) && !Tracks::has(own_cuts->occupied,k) &&
                   !Tracks::has(own_cuts->blocked,pad) && !Tracks::has(own_cuts->occupied,pad) &&
                   own_cuts->contacts.allows(n);
        };
        auto count=[&](size_t group) {
            return std::count_if(groups[group].sites.begin(),groups[group].sites.end(),legal);
        };
        size_t root=0;
        auto fewest=count(root);
        for (size_t i=1;i<job.contacts.size();++i) {
            auto free=count(i);
            if (free<fewest) {root=i;fewest=free;}
        }
        // An MST edge is only a seeded tie-breaker and diagnostic identifier.
        // Every committed branch enlarges this same component, including the
        // other legal landings on the newly reached diffusion or gate.
        std::vector<size_t> rank(groups.size(),link_order.size()),links(groups.size());
        for (size_t k=0;k<link_order.size();++k) {
            auto [a,b]=job.spanning_tree[link_order[k]];
            for (auto g:{a,b}) if (k<rank[g]) {rank[g]=k;links[g]=link_order[k];}
        }
        for (size_t step=1;step<job.contacts.size();++step) {
            std::vector<std::tuple<size_t,int,size_t,size_t>> options;
            for (size_t g=0;g<job.contacts.size();++g) if (parent[g]!=root) {
                size_t free=0;
                int nearest=std::numeric_limits<int>::max();
                for (Node n:groups[g].sites) if (legal(n)) {
                    ++free;
                    for (Node a:groups[root].sites) nearest=std::min(nearest,distance(a,n));
                }
                options.emplace_back(free,nearest,rank[g],g);
            }
            std::sort(options.begin(),options.end());
            if (first && step==1) {
                auto it=std::find_if(options.begin(),options.end(),[&](const auto& choice){
                    return std::get<3>(choice)==*first;
                });
                if (it!=options.end()) std::rotate(options.begin(),it,std::next(it));
            }
            bool joined=false;
            for (const auto& option:options) {
                if (tracks.expired()) return std::nullopt;
                size_t g=std::get<3>(option);
                if (connect(root,g,links[g])) {joined=true;break;}
                if (commit_failed) return std::nullopt;
            }
            if (!joined) {
                if (step>1) retry_group=std::get<3>(options.front());
                return std::nullopt;
            }
        }
        if (job.external && !connect(root,job.contacts.size(),links.back())) return std::nullopt;
    } else for (auto link:link_order) {
        auto [i,j]=job.spanning_tree[link];
        if (!connect(i,j,link)) return std::nullopt;
    }
    NetRoute result{job.name,{},{},port,true,std::move(branches)};
    for (Node n:terminals) result.terminals.push_back(tracks.physical(n));
    for (auto [a,b]:edges) result.edges.emplace_back(tracks.physical(a),tracks.physical(b));
    return result;
}

} // namespace

std::optional<NetRoute> route_job(const Tracks& tracks,const Job& job,
                                  const std::vector<size_t>& links,BranchCutCheck* check) {
    std::optional<size_t> retry;
    auto result=route_tree(tracks,job,links,check,std::nullopt,retry);
    if (!result && retry && !tracks.expired()) {
        // A preceding branch can consume the only compatible contact or cut.
        // Roll back the whole net and try the stranded group first.
        auto blockers=check ? check->blockers:CutWitness{};
        result=route_tree(tracks,job,links,check,retry,retry);
        if (!result && check && check->blockers.empty()) check->blockers=std::move(blockers);
    }
    return result;
}

// Keep both original genes outside this transaction. The second tree is
// searched against the first tree's actual vertices, halos and cut domains.
std::optional<PairSolution> joint_cut_routes(const Tracks& background,const CutRows& fixed,
        const std::array<const Job*,2>& jobs,const std::array<size_t,2>& ids,
        const std::array<const Tracks::Bits*,2>& keepouts,Node hotspot,
        CutHistory& history,unsigned& intercepts,unsigned& trials,std::mt19937_64& seeds) {
    // Both trees are absent here. A terminal shadowed by frozen geometry
    // in every access position cannot be reopened by either ordering.
    std::array<Job,2> available{*jobs[0],*jobs[1]};
    for (size_t side=0;side<2;++side) {
        for (auto& group:available[side].contacts) {
            auto end=std::remove_if(group.begin(),group.end(),[&](Node n) {
                for (int layer:{0,1}) {
                    auto k=background.index({n.col,n.track,layer});
                    if (Tracks::has(background.blocked,k) || (keepouts[side] && Tracks::has(*keepouts[side],k))) return true;
                }
                return false;
            });
            group.erase(end,group.end());
            if (group.empty()) return std::nullopt;
        }
    }
    using Choice=std::pair<size_t,Node>;
    std::array<std::vector<Choice>,2> choices;
    for (size_t side=0;side<2;++side) {
        const auto& groups=available[side].contacts;
        auto distance=[&](Node n){return std::abs(n.col-hotspot.col)+2*std::abs(n.track-hotspot.track);};
        std::vector<std::pair<int,size_t>> local;
        for (size_t g=0;g<groups.size();++g) if (groups[g].size()>1) {
            int nearest=std::numeric_limits<int>::max();
            for (Node n:groups[g]) nearest=std::min(nearest,distance(n));
            local.emplace_back(nearest,g);
        }
        std::sort(local.begin(),local.end());
        auto& options=choices[side];
        // Include the off-corridor alternative of the closest group, even
        // when that landing is far away on a continuous gate.
        for (size_t i=0;i<std::min<size_t>(2,local.size());++i) {
            size_t g=local[i].second;auto sites=groups[g];
            std::shuffle(sites.begin(),sites.end(),seeds);
            auto far=std::max_element(sites.begin(),sites.end(),[&](Node a,Node b){return distance(a)<distance(b);});
            options.push_back({g,*far});
            if (local.size()==1) {
                auto other=std::find_if(sites.begin(),sites.end(),[&](Node n){return !(n==*far);});
                if (other!=sites.end()) options.push_back({g,*other});
            }
        }
        options.insert(options.begin(),{groups.size(),hotspot}); // unrestricted
    }
    // Diagonals try a changed landing on either side before changing both.
    for (size_t sum=0;sum<choices[0].size()+choices[1].size()-1;++sum)
        for (size_t a=0;a<choices[0].size() && a<=sum;++a) {
            size_t b=sum-a;if (b>=choices[1].size()) continue;
            for (int first:{0,1}) {
                if (background.expired()) return std::nullopt;
                ++trials;
                Tracks shared=background;CutRows rows=fixed;PairSolution result;
                for (int side:{first,1-first}) {
                    auto job=available[side];
                    auto [group,n]=choices[side][side==0 ? a:b];
                    if (group<job.contacts.size()) {
                        job.contacts[group]={n};
                        job.spanning_tree.clear();
                        make_spanning_tree(job);
                    }
                    auto trial=shared;
                    if (auto mask=keepouts[side]) for (size_t k=0;k<mask->size();++k)
                        trial.blocked[k]|=(*mask)[k];
                    trial.cut_prices=&history.prices;
                    trial.owner_prices=history.for_owner(ids[side]);
                    std::vector<size_t> links(job.spanning_tree.size());
                    std::iota(links.begin(),links.end(),0);
                    std::shuffle(links.begin(),links.end(),seeds);
                    BranchCutCheck check{rows,int(ids[side]),n7::x(shared.last)+n7::pitch,intercepts,{},0,&history};
                    auto route=route_job(trial,job,links,&check);
                    if (!route) break;
                    result[side]=std::move(*route);
                    if (side!=first) return result;
                    record_cut_route(rows,result[side],ids[side]);
                    shared.contacts.record(result[side]);
                    for (const auto& edge:result[side].edges) for (Point p:{edge.first,edge.second}) {
                        Node v{p.col,p.y/18,p.z};
                        Tracks::mark(shared.occupied,shared.index(v));shared.mark_keepout(shared.blocked,v);
                    }
                }
            }
        }
    return std::nullopt;
}

} // namespace stdgen::routing_detail
