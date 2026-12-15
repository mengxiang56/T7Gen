#include "routing/detail.hpp"
#include "routing/escape.hpp"
#include "tech/tsmc7/access.hpp"
#include "tech/tsmc7/gate_coloring.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include <algorithm>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <ext/pb_ds/priority_queue.hpp>

namespace stdgen::routing_detail {

namespace {
bool window_open(const std::vector<size_t>& blockers,const Tracks::Bits& used) {
    return std::none_of(blockers.begin(),blockers.end(),[&](size_t i){return Tracks::has(used,i);});
}
} // namespace

const std::vector<size_t>& Tracks::window_blockers(int col,int t) const {
    auto& slot=window_halos->at(size_t(t)*(last+1)+col);
    std::call_once(slot.ready,[&] {
        std::vector<size_t> hits;
        const int w=n7::x(last)+n7::pitch,h=physical_rows*n7::height;
        const int px=n7::x(col),k=n7::y(t);
        const n7::Rectangle cut{51,n7::m1_mask(col),px-20,k-20,px+20,k+20};
        const n7::Rectangle pad{32,(k/80)%2 ? 255:256,px-80,k-20,px+80,k+20};
        // Bound the scan even for inward-slid M2: full bar + end gap + access
        // pad radius in X, largest forbidden parallel gap plus pad width in Y.
        constexpr int dc=(368+232+80)/(n7::pitch/2)+1, dt=(758+40)/40+1;
        for (int row=std::max(0,t-dt);row<=std::min(top,t+dt);++row)
            for (int c=std::max(0,col-dc);c<=std::min(last,col+dc);++c)
                for (int z=4;z<=5 && z<levels;++z) {
                    auto other=n7::footprint(c,row,z,w,h);
                    // Each printed VIA1 has a colored cut and its coincident
                    // mask-250 copy. Coverage by that copy always conflicts
                    // with the colored cut at the same location.
                    if (n7::track_conflict(z==4 ? cut:pad,other)) hits.push_back(index({c,row,z}));
                }
        slot.sites=std::move(hits);
    });
    return slot.sites;
}

Tracks::PinWindows Tracks::pin_windows(int col,int bottom,int stem_top,const Bits& used) const {
    PinWindows windows;
    const int w=n7::x(last)+n7::pitch,h=physical_rows*n7::height,px=n7::x(col);
    if (px-80<0 || px+80>w) return windows;
    // k = 40 + 80*i, with 80 half-nm enclosure at both M1 ends (access_sites).
    for (int t=0;t<=top;t+=2) {
        const int k=n7::y(t);
        if (k-80<bottom || k+80>stem_top || k-20<0 || k+20>h) continue;
        const auto& hits=window_blockers(col,t);
        if (window_open(hits,used)) windows.push_back(&hits);
    }
    return windows;
}

const Tracks::PinWindows* Tracks::lost_pin(const Bits& used) const {
    for (const auto& pin:pins) {
        int available=0;
        for (auto hits:pin) if (window_open(*hits,used) && ++available==2) break;
        if (available<2) return &pin;
    }
    return nullptr;
}

void Tracks::protect_pins(const Bits& used) {
    for (const auto& pin:pins) {
        PinWindows live;
        for (auto hits:pin) if (window_open(*hits,used)) live.push_back(hits);
        if (live.size()==2) {
            for (auto hits:live) for (size_t i:*hits) mark(blocked,i);
        } else {
            std::unordered_map<size_t,size_t> counts;
            for (auto hits:live) for (size_t i:*hits)
                if (++counts[i]+1==live.size()) mark(blocked,i);
        }
    }
}

bool Tracks::accept_pin_access(const NetRoute& net,const Bits& added) {
    if (!physical_rows || (pins.empty() && net.pin.z!=3)) return true;
    Bits used=occupied;
    for (size_t i=0;i<used.size();++i) used[i]|=added[i];
    if (lost_pin(used)) return false;
    if (net.pin.z!=3) return true;
    int px=n7::x(net.pin.col),py=n7::y(net.pin.y/18);
    for (auto b:n7::routed_metals(net,n7::x(last)+n7::pitch,physical_rows*n7::height)) {
        if (b.layer!=31 || px<b.left || px>b.right || py<b.bottom || py>b.top) continue;
        auto windows=pin_windows(net.pin.col,b.bottom,b.top,used);
        if (windows.size()<2) return false;
        pins.push_back(std::move(windows));
        return true;
    }
    return false;
}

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

// A multi-row grid can contain tens of thousands of vertices, while local
// branches often touch only a few dozen. Reset the touched entries between
// non-recursive shortest-path calls. Each worker owns its own scratch space.
struct SearchScratch {
    std::vector<Node> parent;
    std::vector<std::int64_t> best;
    std::vector<size_t> touched;
    void prepare(size_t count,bool physical) {
        constexpr auto inf=std::numeric_limits<std::int64_t>::max();
        if (count>parent.size()) {
            parent.resize(count,Node{0,0,-1});
            if (physical) best.resize(count,inf);
        }
        for (size_t i:touched) best[i]=inf;
        touched.clear();
    }
};

// In single-row search, each point is visited on its first enqueue.
// The pairing heap prefers higher g for equal f.
template<class Goal,class Estimate,class Accept>
std::optional<std::vector<Node>> shortest(const Tracks& tracks,const Access& starts,
                                          Goal goal,Estimate estimate,const std::set<Node>& in_use,Accept accept) {
    const bool sparse=tracks.physical_rows && escape_mode()!=EscapeMode::Original;
    static thread_local SearchScratch cached;
    SearchScratch local;
    auto& scratch=sparse ? cached:local;
    scratch.prepare(tracks.node_count(),tracks.physical_rows);
    auto& parent=scratch.parent;
    __gnu_pbds::priority_queue<Frontier,Later,__gnu_pbds::pairing_heap_tag> queue;
    auto& best_cost=scratch.best;
    for (Node a:starts) {
        const auto initial=tracks.negotiation && !in_use.count(a) ? tracks.negotiation->price(tracks.index(a),1) : 0;
        if (sparse) scratch.touched.push_back(tracks.index(a));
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
                Node prev=parent[tracks.index(path.back())];
                if (prev==path.back()) break;
                path.push_back(prev);
            }
            std::reverse(path.begin(),path.end());
            if (accept(path)) return path;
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
            } else if (!reused) {
                next+=base;
                // A non-negative surcharge preserves the original A* lower
                // bound. Never charge for following the net's own tree.
                if (tracks.via_cost && std::abs(a.z-b.z)==2) next+=tracks.via_cost;
                if (tracks.upper_cost && b.z>=5)
                    next+=a.z==b.z ? tracks.upper_cost:4*tracks.upper_cost;
                else if (tracks.prefer_lower && b.z>=5)
                    next+=a.z==b.z ? 4:20;
            }
            if (!best_cost.empty()) {
                if (tracks.landing_cost && !reused) next+=(*tracks.landing_cost)[index];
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
                if (sparse && best_cost[index]==std::numeric_limits<std::int64_t>::max())
                    scratch.touched.push_back(index);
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
    bool escape=escape_mode()!=EscapeMode::Original;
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
    // Removing signal squares cannot create an odd cycle. The rail bars
    // are fixed by the placement in every neighbor scenario. Reuse a
    // verified superset while trying the earlier family's suffix. If that
    // speculative union fails, the actual prefix still gets a full check.
    auto proof=preferred_vg;
    auto covered=[&](auto site){return std::binary_search(proof.begin(),proof.end(),site);};
    auto valid_prefix=[&](size_t i) {
        if (std::all_of(vg.begin(),vg.end(),covered)) return true;
        auto trial=vg;
        for (size_t k=i+1;k<sites.size();++k) if (prefers_vg(sites[k])) trial.push_back(sites[k]);
        if (!ctx.valid(trial)) return trial.size()!=vg.size() && ctx.valid(vg);
        std::sort(trial.begin(),trial.end());
        proof=std::move(trial);
        return true;
    };
    auto search=[&](auto&& self,size_t i)->bool {
        if (i==sites.size()) return true;
        if (std::chrono::steady_clock::now()>=deadline) return false;
        const auto site=sites[i];
        for (bool use_vg:{prefers_vg(site),!prefers_vg(site)}) {
            if (use_vg) {
                vg.push_back(site);
                if (valid_prefix(i) && self(self,i+1)) return true;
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
        if (rules->escape) {
            if (!reachable_contact_window(selected,row.last,row.bridge,n.col,t)) return false;
        } else {
            NetRoute local{};
            for (int c=0;c<=row.last;++c) for (int track:selected[c])
                if (track==4 || track==6) local.terminals.push_back({0,18*track,0,c});
            local.terminals.push_back({0,18*t,0,n.col});
            if (n7::contact_window({&local},row.last,row.bridge).conflicts) return false;
        }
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

std::map<Node,size_t> compulsory_anchors(const std::vector<Job>& jobs) {
    std::map<Node,std::set<size_t>> owners;
    for (size_t i=0;i<jobs.size();++i) for (const auto& group:jobs[i].contacts) {
        if (group.size()!=1) continue;
        auto n=group.front();
        owners[{n.col,n.track,1}].insert(i);
    }
    std::map<Node,size_t> anchors;
    for (const auto& [n,ids]:owners) if (ids.size()==1) anchors.emplace(n,*ids.begin());
    return anchors;
}

std::optional<int> compulsory_cut_conflict(const std::vector<Job>& jobs,int rows,int width,
                                            std::vector<n7::CutSite>& witness) {
    CutRows mandatory(rows);
    for (auto [site,owner]:compulsory_anchors(jobs)) record_cut_node(mandatory,site,owner);
    for (int r=0;r<rows;++r)
        if (!n7::realize_cut_row(mandatory[r],width,nullptr,&witness,false,true)) return r;
    return {};
}

void record_cut_node(CutRows& rows,Node n,int owner) {
    if (n.z!=1 && n.z!=2) return;
    n7::add_site(rows.at(n.track/12),{n.col,n7::local_track(n.track),owner,n.z==2});
}
void record_cut_route(CutRows& rows,const NetRoute& net,int owner) {
    if (rows.empty()) return;
    for (const auto& [a,b]:net.edges) {
        for (auto p:{a,b}) record_cut_node(rows,{p.col,p.y/18,p.z},owner);
        if (a.z==1 && b.z==1 && a.y==b.y)
            for (int c=std::min(a.col,b.col)+1;c<std::max(a.col,b.col);++c)
                record_cut_node(rows,{c,a.y/18,1},owner);
    }
}
CutWitness row_witness(const n7::CutRow& row,int r,int width) {
    CutWitness out;
    for (auto site:n7::cut_conflict(row,width)) {
        std::pair<int,Node> entry{site.owner,{site.col,n7::global_track(r,site.track),site.via ? 2 : 1}};
        if (std::find(out.begin(),out.end(),entry)==out.end()) out.push_back(entry);
    }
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
// Include the implicit VIA1 of a 3<->5 transition as well as explicit M2.
std::vector<Node> upper_obstacles(const Access& path) {
    std::vector<Node> nodes;
    for (size_t i=0;i<path.size();++i) {
        auto n=path[i];
        if (n.z==5) nodes.push_back(n);
        if (i && std::min(path[i-1].z,n.z)==3 && std::max(path[i-1].z,n.z)==5)
            nodes.push_back({n.col,n.track,4});
    }
    return nodes;
}

using Extensions=std::vector<Access>;
std::optional<Extensions> fit_pin(const Tracks& grid,const std::set<Node>& tree,
                                  const Access& path,const Tracks::Bits& used) {
    const Node pin=path.back();
    const int w=n7::x(grid.last)+n7::pitch,h=grid.physical_rows*n7::height;
    std::set<int> tracks;
    for (Node n:path) if (n.z==3 && n.col==pin.col) tracks.insert(n.track);
    for (auto it=tree.lower_bound({pin.col,0,0});it!=tree.end() && it->col==pin.col;++it)
        if (it->z==3) tracks.insert(it->track);
    auto box=[&](int t){return n7::footprint(pin.col,t,3,w,h);};
    auto span=[&](int low,int high) {
        // The writer merges touching pads, including electrically joined
        // branches which reached this column through different vias.
        for (auto it=tracks.lower_bound(low);it!=tracks.begin();) {
            int t=*--it;
            if (box(t).top<box(low).bottom) break;
            low=t;
        }
        for (auto it=tracks.upper_bound(high);it!=tracks.end();++it) {
            if (box(*it).bottom>box(high).top) break;
            high=*it;
        }
        return std::make_pair(low,high);
    };
    auto [first,last]=span(pin.track,pin.track);
    // One graph step is 20 nm. Try up to two 40 nm access pitches,
    // including intermediate vertices and growth at both ends.
    for (int steps=0;steps<=4;++steps) for (int down=0;down<=steps;++down) {
        int lo=first-down,hi=last+steps-down;
        if (lo<0 || hi>grid.top) continue;
        auto [low,high]=span(lo,hi);
        int bottom=box(low).bottom,top=box(high).top;
        if (!n7::legal_m1_length(top-bottom)) continue;
        auto below=tracks.lower_bound(low),above=tracks.upper_bound(high);
        if ((below!=tracks.begin() && bottom-box(*std::prev(below)).top<240) ||
            (above!=tracks.end() && box(*above).bottom-top<240)) continue;
        Extensions extensions;
        auto extend=[&](int start,int end,int step) {
            if (start==end) return true;
            auto& branch=extensions.emplace_back();
            branch.push_back({pin.col,start,3});
            for (int t=start;t!=end;) {
                t+=step;
                Node n{pin.col,t,3};
                auto i=grid.index(n);
                if (Tracks::has(grid.blocked,i) || Tracks::has(grid.occupied,i)) return false;
                branch.push_back(n);
            }
            return true;
        };
        if (extend(first,lo,-1) && extend(last,hi,1) &&
            grid.pin_windows(pin.col,bottom,top,used).size()>=2) return extensions;
    }
    return std::nullopt;
}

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
    const bool pin_access=tracks.physical_rows && (!tracks.negotiation || check);
    Tracks::Bits upper_used;
    if (pin_access && (job.external || !tracks.pins.empty())) {
        upper_used=tracks.occupied;
        own_cuts->protect_pins(upper_used);
    }
    bool commit_failed=false;
    const bool screen_exits=own_cuts && tracks.levels>3 && escape_mode()!=EscapeMode::Original;
    // A new group must either meet the tree on its horizontal M0 interval
    // or leave that interval through an even-column VIA0. Check the target
    // side before flooding a large, mostly open graph from the partial tree.
    auto reachable=[&](const Tracks& trial,const Component& tree,const Component& target,bool& has_pad) {
        auto open=[&](Node n) {
            const auto k=trial.index(n);
            return !Tracks::has(trial.blocked,k) && !Tracks::has(trial.occupied,k);
        };
        for (Node a:target.sites) if (open(a)) {
            for (int dir:{-1,1}) {
                int x=a.col+(dir==1);
                if (dir==1 && !open({a.col,a.track,1})) continue;
                for (;x>=0 && x<=trial.last && open({x,a.track,1});x+=dir) {
                    has_pad=true;
                    if (x%2==0 && open({x,a.track,2}) && open({x,a.track,3})) return true;
                    if (tree.members.count({x,a.track,0}) || tree.members.count({x,a.track,1})) return true;
                }
            }
        }
        return false;
    };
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
        const char* obstacle=to_port ? "port-unreachable" : "no-path";
        Extensions extensions;
        auto any_path=[](const Access&){return true;};
        if (!own_cuts) path=shortest(tracks,source.sites,goal,estimate,in_use,any_path);
        else {
            // A short crossing can put its ascent and descent on cuts
            // that cannot coexist. Try excluding either landing in this
            // branch, while preserving cuts already used by its tree.
            std::vector<std::set<Node>> exclusions(1);
            std::set<std::set<Node>> visited{{}};
            for (size_t i=0;i<exclusions.size() && i<32 && !tracks.expired();++i) {
                Tracks trial=*own_cuts;
                for (auto n:exclusions[i]) Tracks::mark(trial.blocked,trial.index(n));
                bool has_pad=false;
                if (screen_exits && !to_port && !reachable(trial,source,target,has_pad)) {
                    if (i==0) obstacle=has_pad ? "no-m1-exit" : "sealed-landing";
                    continue;
                }
                auto accept=[&](const Access& candidate) {
                    if (!pin_access || !to_port) return true;
                    auto used=upper_used;
                    for (Node n:upper_obstacles(candidate)) Tracks::mark(used,tracks.index(n));
                    auto fit=fit_pin(trial,in_use,candidate,used);
                    if (!fit) {obstacle="pin-window";return false;}
                    extensions=std::move(*fit);
                    return true;
                };
                path=shortest(trial,source.sites,goal,estimate,in_use,accept);
                if (!path) {
                    // The first tree group can itself be sealed. Do not label
                    // an already grown source tree as a stranded M0 terminal.
                    bool source_pad=false;
                    if (tracks.failures && i==0 && screen_exits && !to_port &&
                        std::all_of(source.sites.begin(),source.sites.end(),[](Node n){return n.z==0;}) &&
                        !reachable(trial,target,source,source_pad))
                        obstacle=source_pad ? "source-no-m1-exit" : "source-sealed-landing";
                    continue;
                }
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
                        obstacle="contact-spacing";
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
                    obstacle="contact-selection";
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
                // Several individually legal obstacles on this branch can
                // jointly close a pin. Retry A* excluding each contributor.
                auto used=upper_used;
                if (path && !used.empty()) {
                    auto added=upper_obstacles(*path);
                    for (Node n:added) Tracks::mark(used,tracks.index(n));
                    if (auto pin=trial.lost_pin(used)) {
                        obstacle="lost-pin-window";
                        for (Node n:added) {
                            auto k=tracks.index(n);
                            if (Tracks::has(upper_used,k)) continue;
                            if (std::none_of(pin->begin(),pin->end(),[&](auto hits){
                                return std::binary_search(hits->begin(),hits->end(),k) && window_open(*hits,upper_used);
                            })) continue;
                            auto next=exclusions[i];next.insert(n);
                            if (visited.insert(next).second) exclusions.push_back(std::move(next));
                        }
                        path.reset();continue;
                    }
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
                if (path) {
                    own_cuts->contacts=std::move(contacts);
                    if (used!=upper_used) {
                        upper_used=std::move(used);
                        own_cuts->protect_pins(upper_used);
                    }
                    break;
                }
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
                observed_pair ? "same-branch-cut" : obstacle,observed_pair);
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
        // Once a branch has chosen a gate landing, grow subsequent branches
        // from the routed tree. Starting at another landing would put the
        // resistance of the PO stripe in series with an entire subtree.
        if (job.metal_gate_tree) {
            auto unused=[&](Node n) {
                if (n.z!=0 || !(n.col%2) || terminals.count(n)) return false;
                source.members.erase(n);
                return true;
            };
            source.sites.erase(std::remove_if(source.sites.begin(),source.sites.end(),unused),source.sites.end());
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
        for (const auto& extension:extensions) {
            auto& wire=branches.emplace_back();
            for (Node n:extension) {
                source.add(n);
                in_use.insert(n);
                wire.push_back(tracks.physical(n));
            }
            for (size_t i=1;i<extension.size();++i) add_edge(extension[i-1],extension[i]);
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
        // Record the shuffled edge ranks for deterministic group tie-breaking.
        // Every committed branch enlarges this same component, including the
        // other legal landings on the newly reached diffusion or gate.
        std::vector<size_t> rank(groups.size(),link_order.size()),links(groups.size());
        for (size_t k=0;k<link_order.size();++k) {
            auto [a,b]=job.spanning_tree[link_order[k]];
            for (auto g:{a,b}) if (k<rank[g]) {rank[g]=k;links[g]=link_order[k];}
        }
        // A seeded MST edge supplies a second tree-growth policy. Growing
        // from its endpoint can reserve a different M1 trunk for the same net.
        const bool by_distance=!tracks.negotiation && !link_order.empty() && link_order.front()%2!=0;
        // Seed some multi-terminal trees with a long branch, then grow
        // short taps from the trunk. Leave the two original seeds available.
        const bool spine=by_distance && (link_order.front()&2) && escape_mode()==EscapeMode::Explore;
        size_t root=0;
        if (by_distance) {
            auto [a,b]=job.spanning_tree[link_order.front()];
            root=a<job.contacts.size() ? a:b;
        } else {
            auto fewest=count(root);
            for (size_t i=1;i<job.contacts.size();++i) {
                auto free=count(i);
                if (free<fewest) {root=i;fewest=free;}
            }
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
                if (spine && step==1 && free)
                    options.emplace_back(std::numeric_limits<int>::max()-nearest,int(free),rank[g],g);
                else if (by_distance) options.emplace_back(nearest,int(free),rank[g],g);
                else options.emplace_back(free,nearest,rank[g],g);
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
    if (tracks.physical_rows) {
        std::vector<n7::Rectangle> bars;
        for (Node n:in_use) if (n.z==5)
            bars.push_back(n7::footprint(n.col,n.track,5,n7::x(tracks.last)+n7::pitch,
                                         tracks.physical_rows*n7::height));
        if (!n7::legal_m2_corners(std::move(bars))) return std::nullopt;
    }
    NetRoute result{job.name,{},{},port,true,std::move(branches)};
    for (Node n:terminals) result.terminals.push_back(tracks.physical(n));
    for (auto [a,b]:edges) result.edges.emplace_back(tracks.physical(a),tracks.physical(b));
    return result;
}

} // namespace

// Local ports become attachment regions when sibling rows are composed.
// Their M0 trees already paid for legal cuts and contacts. Connect those
// regions on any free metal, then replay the merged tree including M0 cuts.
std::optional<NetRoute> join_subtrees(const Tracks& reserved,const Job& job,
                                      const std::vector<const NetRoute*>& parts) {
    if (parts.size()<2 || reserved.levels<6) return {};
    auto grid=reserved;
    NetRoute result{job.name,{},{},{0,0,-1},true,{}};
    std::vector<std::set<Node>> regions;
    std::set<Node> used;
    for (auto* part:parts) {
        if (part->pin.z!=3) return {};
        if (job.external && result.pin.z<0) result.pin=part->pin;
        auto& region=regions.emplace_back();
        result.terminals.insert(result.terminals.end(),part->terminals.begin(),part->terminals.end());
        result.paths.insert(result.paths.end(),part->paths.begin(),part->paths.end());
        result.edges.insert(result.edges.end(),part->edges.begin(),part->edges.end());
        for (auto [a,b]:part->edges) for (Point p:{a,b}) {
            Node n{p.col,p.y/18,p.z};
            if (Tracks::has(grid.blocked,grid.index(n))) return {};
            if (n.z==1 || n.z==3 || n.z==5) region.insert(n);
            used.insert(n);
        }
        if (region.empty()) return {};
    }
    if (!covers_contacts(result,job)) return {};
    for (Node n:used) if (n.z==2 || n.z==4) grid.mark_keepout(grid.blocked,n,n7::NetRelation::Same);
    auto upper=grid.occupied;
    for (Node n:used) if (n.z>=4) Tracks::mark(upper,grid.index(n));
    if (grid.lost_pin(upper)) return {};
    grid.protect_pins(upper);
    auto tree=std::move(regions.back());
    regions.pop_back();
    while (!regions.empty()) {
        std::map<Node,size_t> goals;
        for (size_t j=0;j<regions.size();++j) for (Node n:regions[j]) goals.emplace(n,j);
        std::optional<Access> path;
        std::vector<std::set<Node>> bans(1);
        for (size_t k=0;k<bans.size() && k<6 && !grid.expired();++k) {
            auto trial=grid;
            for (auto n:bans[k]) Tracks::mark(trial.blocked,trial.index(n));
            path=shortest(trial,Access(tree.begin(),tree.end()),[&](Node n){return goals.count(n);},
                           [](Node){return 0;},used,[](const Access&){return true;});
            if (!path) continue;
            auto next=upper;
            std::vector<Node> holes;
            auto retry=[&](Node n){
                auto b=bans[k];
                b.insert(n);
                bans.push_back(std::move(b));
            };
            for (auto n:upper_obstacles(*path)) Tracks::mark(next,grid.index(n));
            for (size_t j=1;j<path->size();++j) {
                auto p=path->at(j-1),q=path->at(j);
                if (p.z==q.z) continue;
                Node n{p.col,p.track,(p.z+q.z)/2};
                auto it=std::find_if(holes.begin(),holes.end(),[&](Node a){return a.z==n.z && trial.geometry_conflict(a,n,n7::NetRelation::Same);});
                if (it!=holes.end()) {retry(n);retry(*it);path.reset();break;}
                holes.push_back(n);
            }
            if (!path) continue;
            if (auto pin=grid.lost_pin(next)) {
                for (auto n:upper_obstacles(*path)) for (auto hits:*pin)
                    if (std::binary_search(hits->begin(),hits->end(),grid.index(n))) {retry(n);break;}
                path.reset();continue;
            }
            upper=std::move(next);
            grid.protect_pins(upper);
            break;
        }
        if (!path) return {};
        auto& branch=result.paths.emplace_back();
        branch.push_back(grid.physical(path->front()));
        for (size_t i=1;i<path->size();++i) {
            auto a=(*path)[i-1],b=(*path)[i];
            if (a.z!=b.z) {
                Node via{a.col,a.track,(a.z+b.z)/2};
                grid.mark_keepout(grid.blocked,via,n7::NetRelation::Same);
                branch.push_back(grid.physical(via));
            }
            branch.push_back(grid.physical(b));
        }
        for (size_t i=1;i<branch.size();++i) result.edges.emplace_back(branch[i-1],branch[i]);
        tree.insert(path->begin(),path->end());
        const auto index=goals.at(path->back());
        tree.insert(regions[index].begin(),regions[index].end());
        regions.erase(regions.begin()+index);
    }
    return result;
}

std::optional<NetRoute> route_job(const Tracks& tracks,const Job& job,
                                  const std::vector<size_t>& links,BranchCutCheck* check) {
    // Every physical terminal must reach its own M0 pad. When a frozen
    // owner already blocks every pad, no alternate tree can help.
    if (tracks.physical_rows && escape_mode()==EscapeMode::Explore) {
        auto available=[&](Node n) {
            for (int z:{0,1}) {
                auto index=tracks.index({n.col,n.track,z});
                if (Tracks::has(tracks.blocked,index) || Tracks::has(tracks.occupied,index)) return false;
            }
            return true;
        };
        for (size_t g=0;g<job.contacts.size();++g) {
            const auto& group=job.contacts[g];
            if (std::none_of(group.begin(),group.end(),available)) {
                if (check) check->blockers.clear();
                if (tracks.failures) tracks.failures->add(job.name,g,g,"sealed-landing",std::nullopt);
                return std::nullopt;
            }
        }
    }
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
                    Tracks::Bits added(shared.occupied.size());
                    for (const auto& edge:result[side].edges) for (Point p:{edge.first,edge.second}) {
                        Node v{p.col,p.y/18,p.z};
                        Tracks::mark(added,shared.index(v));shared.mark_keepout(shared.blocked,v);
                    }
                    if (!shared.accept_pin_access(result[side],added)) break;
                    for (size_t k=0;k<added.size();++k) shared.occupied[k]|=added[k];
                }
            }
        }
    return std::nullopt;
}

} // namespace stdgen::routing_detail
