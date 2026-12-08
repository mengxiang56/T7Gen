#include "core.hpp"
#include "tsmc7/channel.hpp"
#include "tsmc7/block_contacts.hpp"
#include "tsmc7/physical_tracks.hpp"
#include "tsmc7/native_contacts.hpp"
#include "tsmc7/sat_router.hpp"
#include <memory>
#include "tsmc7/incremental_cuts.hpp"
#include "tsmc7/islands.hpp"
#include "tsmc7/trails.hpp"
#include "tsmc7/trunk.hpp"
#include "tsmc7/bus_route.hpp"
#include "tsmc7/gate_coloring.hpp"
#include "tsmc7/access.hpp"
#include "tsmc7/pin_access.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <iterator>
#include <limits>
#include <cmath>
#include <iostream>
#include <numeric>
#include <random>
#include <map>
#include <optional>
#include <ext/pb_ds/priority_queue.hpp>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace stdgen {
namespace routing_detail {
// GraphBuilder::setAdjUnidrection (0x473d60): five interior H tracks per row,
// V tracks on even half-CPP columns. The search graph uses metal levels only.
// Intermediate cut levels 2 and 4 are expanded when storing the result.
struct Node {
    int col, track, z;
    bool operator<(const Node& rhs) const {
        return std::tie(col, track, z) < std::tie(rhs.col, rhs.track, rhs.z);
    }
    bool operator==(const Node& rhs) const {
        return col == rhs.col && track == rhs.track && z == rhs.z;
    }
};

using Access = std::vector<Node>;  // equivalent contacts for one physical terminal
struct Job {
    std::string name;
    std::vector<Access> contacts;
    bool external;
    std::vector<std::pair<std::size_t,std::size_t>> spanning_tree;
    Node virtual_site{0,0,7};
};

} // namespace routing_detail
namespace {
using routing_detail::Access;
using routing_detail::Node;
using routing_detail::Job;
using Row = std::map<int,std::pair<std::string,int>>;
Row row_columns(const std::vector<Placed>& devices, int row,bool h240=false) {
    Row columns;
    for (const auto& p : devices) {
        if (p.row != row) continue;
        const auto& f = p.fet;
        const char* opposite_rail = f.pmos ? "VSS" : "VDD";
        if (f.drain==opposite_rail || f.source==opposite_rail)
            std::cerr<<f.name<<": original rail template ties an opposite-rail diffusion to the local row supply; verify connectivity\n";
        if ((f.gate=="VSS" || f.gate=="VDD") && !(h240 && (n7::local_short(f) || n7::rail_capacitor(f))))
            std::cerr<<f.name<<": original rail template leaves this supply gate without a rail contact; verify connectivity\n";
        auto put = [&](int col, const std::string& net) {
            auto [it, added] = columns.emplace(col, std::make_pair(net, f.fins));
            if (!added && it->second.first != net)
                throw std::runtime_error("diffusion short at column " + std::to_string(col));
            it->second.second = std::min(it->second.second, f.fins);
        };
        put(p.x, p.flipped ? f.source : f.drain);
        put(p.x + 1, f.gate);
        put(p.x + 2, p.flipped ? f.drain : f.source);
    }
    return columns;
}

// Net_info::setMstOrder (0x47de10) and calculateEdgeWeight (0x490730):
// the complete graph includes the logical layer-4 port at the integer mean
// of the device access centers; Kruskal ranks its edges by Euclidean distance.
void make_spanning_tree(Job& job) {
    std::vector<std::array<double,3>> center;
    int x_sum=0,y_sum=0;
    for (const auto& set:job.contacts) {
        double x=0,y=0;
        for (Node v:set) {x+=v.col; y+=v.track;}
        x/=set.size(); y/=set.size();
        center.push_back({x,y,0});
        x_sum+=static_cast<int>(x); y_sum+=static_cast<int>(y);
    }
    if (job.external) {
        const int count=static_cast<int>(center.size());
        job.virtual_site={x_sum/count,y_sum/count,7};
        center.push_back({static_cast<double>(job.virtual_site.col),static_cast<double>(job.virtual_site.track),4});
    }
    using Link=std::tuple<double,std::size_t,std::size_t>;
    std::vector<Link> links;
    for (std::size_t i=0;i<center.size();++i) for (std::size_t j=i+1;j<center.size();++j) {
        auto a=center[i], b=center[j];
        double x=a[0]-b[0],y=a[1]-b[1],z=a[2]-b[2];
        links.emplace_back(x*x+y*y+z*z,i,j);
    }
    // LEMON SmartGraph::EdgeIt starts at the last inserted edge. Kruskal's
    // comparator uses only the weight, including when several edges tie.
    std::reverse(links.begin(),links.end());
    std::sort(links.begin(),links.end(),[](const Link& a,const Link& b){
        return std::get<0>(a)<std::get<0>(b);
    });
    std::vector<std::size_t> component(center.size());
    std::iota(component.begin(),component.end(),0);
    for (auto [distance,i,j]:links) {
        (void)distance;
        auto first=component[i],second=component[j];
        if (first==second) continue;
        job.spanning_tree.emplace_back(i,j);
        std::replace(component.begin(),component.end(),second,first);
        if (job.spanning_tree.size()+1==center.size()) break;
    }
}

std::vector<Job> build_jobs(const Cell& cell, const Placement& p, const Config& cfg,bool build_tree=true) {
    std::vector<Job> jobs;
    std::unordered_map<std::string, std::vector<Access>> by_net;
    const bool n7 = cfg.technology == "tsmc7-h240-p57-svt";
    // GraphBuilder::GraphBuilder (0x475e80), addPins (0x4751f0).
    for (int row=0; row<cfg.rows; ++row) {
        const bool p_on_top = (cfg.nppn == 1) != (row % 2 != 0);
        auto lower = row_columns(p_on_top ? p.n : p.p,row,n7);
        auto upper = row_columns(p_on_top ? p.p : p.n,row,n7);
        const int offset = 12*row;
        // The shipped GCC table inserts bottom then top at each column, and
        // grows before the last bucket fills. Iteration order becomes net ID.
        for (int col=0;col<=p.width;++col) for (const Row* band:{&lower,&upper}) {
            const auto it=band->find(col);
            if (it==band->end() || by_net.count(it->second.first)) continue;
            if (by_net.size()+1>=by_net.bucket_count()) by_net.rehash(by_net.bucket_count()*2);
            by_net.try_emplace(it->second.first);
        }
        std::set<int> straps[2];
        if (n7) for (int top:{0,1}) {
            n7::RailGateRuns rail(top ? p.p : p.n);
            straps[top]=std::move(rail.straps);
            for (const auto& run:rail.runs) {
                Job supply{top ? "VDD" : "VSS",{},{},{}};
                const auto& opposite=top ? lower : upper;
                bool continuous=std::all_of(run.begin(),run.end(),[&](int c) {
                    auto other=opposite.find(c);
                    return other==opposite.end() || other->second.first==supply.name;
                });
                // With continuous poly, use the far inner track to avoid an
                // MP coloring triangle between the OD strap and adjacent taps.
                int t=(bool(top)!=continuous) ? 6 : 4;
                for (int c:run) supply.contacts.push_back({{c,t,1}});
                if (build_tree) make_spanning_tree(supply);
                jobs.push_back(std::move(supply));
            }
        }
        for (int top=0;top<2;++top) if (p.gap_strap[top]>=0) {
            int c=p.gap_strap[top];
            auto& band=top ? upper : lower;
            for (int gate:{c-1,c+1}) {
                band[gate]=band.at(c-2);
                straps[top].insert(gate);
            }
        }
        // Local MP straps can join several MDs. When two straps share an
        // uncut poly gate they already connect the two rows without M0.
        const int stride=p.width+1;
        std::vector<int> component(2*stride);
        std::iota(component.begin(),component.end(),0);
        auto root=[&](int node) {
            while (component[node]!=node) node=component[node];
            return node;
        };
        std::map<int,Access> local;
        std::map<int,std::string> local_name;
        if (p.plan_contacts) {
            for (int top=0;top<=1;++top)
                for (int gate:straps[top]) component[root(top*stride+gate+1)]=root(top*stride+gate-1);
            for (int gate:straps[0]) if (straps[1].count(gate) && lower.at(gate).first==upper.at(gate).first)
                component[root(stride+gate-1)]=root(gate-1);
            if (p.md_bridge>=0) {
                component[root(stride+p.md_bridge)]=root(p.md_bridge);
                if (p.bridge_source_n>=0) {
                    component[root(p.bridge_source_n)]=root(p.md_bridge);
                    component[root(stride+p.bridge_source_p)]=root(p.md_bridge);
                    if (p.bridge_source_n!=p.md_bridge)
                        for (int t:{2,4}) local[root(p.md_bridge)].push_back({p.md_bridge,t,1});
                    if (p.bridge_source_p!=p.md_bridge)
                        for (int t:{6,8}) local[root(p.md_bridge)].push_back({p.md_bridge,t,1});
                }
            }
        }
        // GraphBuilder records all diffusion groups before the gate groups.
        for (int parity : {0,1}) for (int col=parity; col<=p.width; col+=2) {
            auto lo = lower.find(col), hi = upper.find(col);
            if (col % 2 && ((lo != lower.end() && hi != upper.end()) ||
                            (n7 && (lo != lower.end() || hi != upper.end())))) {
                if (lo!=lower.end() && hi!=upper.end() && lo->second.first != hi->second.first) {
                    if (!n7) throw std::runtime_error("split gates in a column require a gate-cut model");
                    for (int top=0;top<=1;++top) if (!straps[top].count(col)) {
                        int track=top ? 6 : 4;
                        auto [first,last]=n7::inner_columns(p);
                        bool blocked=p.inner_access_col>=0 && p.inner_access_track==track
                                     && col>=first-1 && col<=last+1;
                        by_net[(top ? hi : lo)->second.first].push_back(blocked ? Access{} : Access{{col,track,1}});
                    }
                    continue;
                }
                bool strapped=n7 && (straps[0].count(col) || straps[1].count(col));
                if (strapped && !p.gate_strap_access) continue;
                Access sites;
                for (int t=n7 ? 2 : 1; t<=(n7 ? 3 : 5); ++t) {
                    if (!p.cmd_sites.empty() &&
                        ((std::max(0,p.cmd_sites[col/2])|std::max(0,p.cmd_sites[col/2+1])) & (t==2 ? 1 : 2))) continue;
                    if (n7 && p.inner_access_col>=0 && 2*t==p.inner_access_track) {
                        auto [first,last]=n7::inner_columns(p);
                        if (col>=first-1 && col<=last+1) continue;
                    } // MP must clear the extended MD.
                    sites.push_back({col,offset+2*t,1});
                }
                const auto& gate = lo!=lower.end() ? lo->second.first : hi->second.first;
                if (strapped) {
                    // MP already joins this poly gate to its adjacent diffusion.
                    // A contact on the gate is another access to the SAME terminal.
                    int id=root((straps[0].count(col) ? 0 : stride)+col-1);
                    local[id].insert(local[id].end(),sites.begin(),sites.end());
                } else by_net[gate].push_back(std::move(sites));
                continue;
            }
            for (bool top : {false, true}) {
                const auto& row = top ? upper : lower;
                const auto it = row.find(col);
                if (it == row.end()) continue;
                const auto& [net,fins] = it->second;
                // A one-fin diffusion offers only its outer access track.
                int count = col % 2 ? (top ? 2 : 3) : std::min(fins,2);
                Access access;
                if (n7) {
                    if (col % 2) throw std::runtime_error("H240 requires aligned gate pairs");
                    if (p.plan_contacts) {
                        int id=root(top*stride+col);
                        local_name[id]=net;
                        local[id].push_back({col,top ? 8 : 2,1});
                        if (p.cmd_sites.empty() || (p.cmd_sites[col/2] & (top ? 2 : 1)))
                            local[id].push_back({col,top ? 6 : 4,1});
                        continue;
                    }
                    if (straps[top].count(col-1)) continue;
                    const int outer=top ? 8 : 2, inner=top ? 6 : 4;
                    for (int next=col;straps[top].count(next+1);next+=2)
                        access.push_back({next+2,outer,1});
                    if (p.flexible_contacts && p.inner_access_col>=0 && p.inner_access_track==inner) {
                        auto [first,last]=n7::inner_columns(p);
                        if (col>=first && col<=last) access.push_back({col,inner,1});
                    }
                    const bool moved=!p.flexible_contacts && col==p.inner_access_col && p.inner_access_track==inner;
                    access.push_back({col,moved ? inner : outer,1});
                } else for (int i=0; i<count; ++i) access.push_back({col,offset+2*(top ? 6-count+i : i+1),1});
                by_net[net].push_back(std::move(access));
            }
        }
        for (auto& [id,sites]:local) by_net[local_name.at(id)].push_back(std::move(sites));
    }
    for (auto& [name, contacts] : by_net) {
        const bool dummy = name=="GATEDUMMY" || name=="DUMMY" || name=="GateDDB" || name=="DSDDB";
        if (name=="VDD" || name=="VSS" || (!n7 && dummy)) continue;
        bool external = std::find(cell.pins.begin(),cell.pins.end(),name) != cell.pins.end();
        if (external || contacts.size()>1) {
            jobs.push_back({name,std::move(contacts),external,{}});
            if (build_tree && std::none_of(jobs.back().contacts.begin(),jobs.back().contacts.end(),
                             [](const Access& sites){return sites.empty();})) make_spanning_tree(jobs.back());
        }
    }
    for (const auto& pin: cell.pins)
        if (pin!="VDD" && pin!="VSS" && !(n7 && (pin=="VPP" || pin=="VBB")) && !by_net.count(pin))
            std::cerr<<pin<<": port has no transistor access and is omitted from routing\n";
    return jobs;
}

// One observation per failed branch attempt. Keep counts per tree edge and reason.
struct BranchFailures {
    struct Sample {
        unsigned count=0;
        std::optional<std::pair<Node,Node>> cuts;
    };
    std::map<std::tuple<std::string,size_t,size_t,std::string>,Sample> edges;
    void add(const std::string& net,size_t i,size_t j,const char* reason,
             const std::optional<std::pair<Node,Node>>& cuts) {
        auto& sample=edges[{net,i,j,reason}];
        if (!sample.count) sample.cuts=cuts;
        ++sample.count;
    }
};
struct NegotiationCosts {
    std::vector<int> demand,history;
    int present=0;
    explicit NegotiationCosts(size_t size):demand(size),history(size,1) {}
    std::int64_t price(size_t i,int base) const {
        return std::int64_t(base)*history[i]*(1+std::int64_t(present)*demand[i]);
    }
};
class Tracks {
public:
    using Bits=std::vector<std::uint64_t>;
    Tracks(int columns,int pitch,int rows,bool h240=false,int cap=2) : last(columns),step(pitch),top(h240 ? (rows>1 ? 12*rows-2 : 8) : 12*rows),n7(h240),
        physical_rows(h240 && rows>1 ? rows:0),levels(physical_rows ? 2*cap+2 : 6),
        occupied((node_count()+63)/64),blocked(occupied.size()),devices(occupied.size()) {}
    int last,step,top;
    bool n7;
    int physical_rows,levels;
    std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max();
    bool expired() const {return physical_rows && std::chrono::steady_clock::now()>=deadline;}
    using HaloCache=std::map<Node,std::vector<std::size_t>>;
    std::shared_ptr<HaloCache> halos=std::make_shared<HaloCache>();
    std::shared_ptr<HaloCache> same_net_halos=std::make_shared<HaloCache>();
    const std::vector<int>* landing_cost=nullptr;
    const std::vector<int>* cut_prices=nullptr;
    const std::vector<int>* owner_prices=nullptr;
    const NegotiationCosts* negotiation=nullptr;
    bool static_m0_protection=true;
    bool variable_via0=false;
    BranchFailures* failures=nullptr;
    bool m2_jumps = false;
    int jump_track=0;
    bool stagger = false;
    bool plan_contacts=false;
    const Placement* devices_layout=nullptr;
    std::shared_ptr<const std::set<std::pair<int,int>>> cpo_pairs;
    int bridge=-1;
    Bits occupied,blocked,devices;
    std::size_t node_count() const {return (static_cast<std::size_t>(last)+1)*(top+1)*levels;}
    std::size_t index(Node n) const {
        return (static_cast<std::size_t>(n.track)*(last+1)+n.col)*levels+n.z;
    }
    static void mark(Bits& bits,std::size_t i) {bits[i/64]|=std::uint64_t(1)<<(i%64);}
    static bool has(const Bits& bits,std::size_t i) {return (bits[i/64]>>(i%64))&1;}
    void reserve(const Bits& used,const Bits& keepout) {
        for (std::size_t i=0;i<used.size();++i) {
            occupied[i]|=used[i]; blocked[i]|=keepout[i];
        }
    }
    // SimpleRouter::checkDRC (0x490b60) rejects a metal grid vertex if
    // another net occupies a cardinal neighbor on the same logical level.
    bool geometry_conflict(Node a,Node b,n7::NetRelation relation) const {
        int w=n7::x(last)+n7::pitch,h=physical_rows*n7::height;
        auto box=[&](Node n,int z){return n7::footprint(n.col,n.track,z,w,h);};
        auto ca=box(a,a.z),cb=box(b,b.z);
        if (a.z==0 && b.z==0 && cpo_pairs &&
            cpo_pairs->count(std::minmax(int(index(a)),int(index(b))))) return true;
        if (a.z==2) {
            auto ma=box(a,3),mb=box(b,3);
            if (!variable_via0) return n7::track_conflict(ca,cb,relation,&ma,&mb);
            for (int da:{0,-5,5}) for (int db:{0,-5,5}) {
                auto va=ca,vb=cb;va.left+=da;va.right+=da;vb.left+=db;vb.right+=db;
                if (!n7::track_conflict(va,vb,relation,&ma,&mb)) return false;
            }
            return true;
        }
        return n7::track_conflict(ca,cb,relation);
    }
    const std::vector<size_t>& halo(Node n,n7::NetRelation relation) const {
        auto& cache=relation==n7::NetRelation::Same ? *same_net_halos : *halos;
        auto [it,inserted]=cache.try_emplace(n);
        if (inserted) {
            // M0 pads only cover the adjacent half-CPP columns on this track.
            const int dc=n.z==1 ? 1:20, dt=n.z==1 ? 0:36;
            for (int c=std::max(0,n.col-dc);c<=std::min(last,n.col+dc);++c)
                for (int t=std::max(0,n.track-dt);t<=std::min(top,n.track+dt);++t)
                    if (geometry_conflict(n,{c,t,n.z},relation)) it->second.push_back(index({c,t,n.z}));
            if (n.z==0 && cpo_pairs) {
                // A PO domain can extend beyond the local spacing halo.
                int id=index(n);
                for (auto [a,b]:*cpo_pairs) {
                    int other=a==id ? b : b==id ? a : -1;
                    if (other>=0 && std::abs(other/levels/(last+1)-n.track)>dt)
                        it->second.push_back(other);
                }
            }
        }
        return it->second;
    }
    void mark_keepout(Bits& bits,Node n,n7::NetRelation relation=n7::NetRelation::Different) const {
        mark(bits,index(n));
        if (physical_rows) {
            for (auto i:halo(n,relation)) mark(bits,i);
            return;
        }
        if (n.z==0) return;
        if (n7 && n.z==5) {
            for (int c=0;c<=last;++c) mark(bits,index({c,n.track,5}));
            return;
        }
        if (n7 && n.z==3) {
            // The writer forms one continuous vertical conductor per M1 column.
            for (int t=2;t<=top;++t) mark(bits,index({n.col,t,3}));
            return;
        }
        if (n.col>0) mark(bits,index({n.col-1,n.track,n.z}));
        if (n.col<last) mark(bits,index({n.col+1,n.track,n.z}));
        if (n.track>0) mark(bits,index({n.col,n.track-1,n.z}));
        if (n.track<top) mark(bits,index({n.col,n.track+1,n.z}));
    }
    Point physical(Node n) const {
        const long long x=static_cast<long long>(n.col)*step;
        if (x>std::numeric_limits<int>::max() || x<std::numeric_limits<int>::min())
            throw std::overflow_error("route coordinate is outside integer range");
        return {static_cast<int>(x),n.track*18,n.z,n.col};
    }
    struct Neighbors {
        std::array<Node,6> nodes;
        std::size_t count=0;
        void push_back(Node n) {nodes[count++]=n;}
        const Node* begin() const {return nodes.data();}
        const Node* end() const {return nodes.data()+count;}
    };
    Neighbors neighbors(Node a) const {
        Neighbors out;
        if (physical_rows) {
            if (a.z==0) {out.push_back({a.col,a.track,1});return out;}
            if (a.z%4==1) {
                if (a.col>0) out.push_back({a.col-1,a.track,a.z});
                if (a.col<last) out.push_back({a.col+1,a.track,a.z});
            } else {
                if (a.track>0) out.push_back({a.col,a.track-1,a.z});
                if (a.track<top) out.push_back({a.col,a.track+1,a.z});
            }
            if (a.z==1 && has(devices,index({a.col,a.track,0}))) out.push_back({a.col,a.track,0});
            if (a.col%2==0 && a.track%2==0) {
                for (int z:{a.z-2,a.z+2}) {
                    if (z<1 || z>=levels || (z==1 && !n7::signal_track(a.track))) continue;
                    Node cut{a.col,a.track,(z+a.z)/2};
                    if (!has(blocked,index(cut))) out.push_back({a.col,a.track,z});
                }
            }
            return out;
        }
        if (a.z==0) out.push_back({a.col,a.track,1});
        if (a.z==1 || a.z==5) {
            if (a.col>0) out.push_back({a.col-1,a.track,a.z});
            if (a.col<last) out.push_back({a.col+1,a.track,a.z});
            if (a.col%2==0) out.push_back({a.col,a.track,3});
            if (a.z==1 && has(devices,index({a.col,a.track,0}))) out.push_back({a.col,a.track,0});
        } else if (a.z==3) {
            if (a.track>(n7 ? 2 : 0)) out.push_back({a.col,a.track-1,3});
            if (a.track<top) out.push_back({a.col,a.track+1,3});
            if (a.track%2==0 && a.track%12 != 0) {
                out.push_back({a.col,a.track,1});
                if (!n7 || (m2_jumps && (!jump_track || jump_track==a.track))) out.push_back({a.col,a.track,5});
            }
        }
        return out;
    }
};

int level(Node n) {return (n.z+1)/2;}
int distance(Node a,Node b) {
    return std::abs(a.col-b.col)+3*std::abs(a.track-b.track)+5*std::abs(level(a)-level(b));
}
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

// connectPinSets (0x492ae0) visits a grid point at its first enqueue. The
// native pairing heap prefers higher g for equal f and has no coordinate tie.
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
        if (Tracks::has(tracks.blocked,tracks.index(a))) continue;
        if (goal(a)) {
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
// Each physical terminal is a set of equivalent z=0 landing sites. Upon
// connecting two sets, retain both sets AND the completed metal as future
// branch points (SimpleRouter::updateSet at 0x491e60). A diffusion/gate can
// therefore acquire more than one contact without an unnecessary metal wire.
using CutRows=std::vector<n7::CutRow>;
using CutWitness=std::vector<std::pair<int,Node>>;

// One price field per fixed-placement population, shared across retried trees.
struct CutHistory {
    std::vector<int> prices;
    std::vector<unsigned> hits;
    std::map<size_t,std::vector<int>> owner_cost;
    const std::vector<int>* for_owner(size_t net) const {
        auto it=owner_cost.find(net);
        return it==owner_cost.end() ? nullptr:&it->second;
    }
    void contest(const Tracks& grid,size_t owner,Node n) {
        auto& price=owner_cost[owner];
        if (price.empty()) price.resize(prices.size());
        auto& value=price[grid.index(n)];
        value=std::min(512,value+8);
    }
    unsigned updates=0;
    explicit CutHistory(size_t count):prices(count),hits(count) {}
    void learn(const Tracks& grid,const CutWitness& conflict) {
        std::set<Node> sites;
        for (const auto& entry:conflict) sites.insert(entry.second);
        for (Node site:sites) {
            auto idx=grid.index(site);
            unsigned n=++hits[idx];
            // Logarithmic growth keeps a frequently congested mandatory
            // landing usable. Every transition retains its hard spacing tests.
            if ((n&(n-1))==0) {prices[idx]+=3;++updates;}
        }
    }
};

struct PairWindows {
    struct Window {Node center;unsigned visits;};
    std::map<std::pair<size_t,size_t>,std::vector<Window>> pairs;
    enum class Action {Single,Joint,Hold};
    Action observe(size_t a,size_t b,Node n) {
        auto& windows=pairs[std::minmax(a,b)];
        for (auto& w:windows) if (w.center.track==n.track && std::abs(w.center.col-n.col)<=2) {
            ++w.visits;
            return w.visits==2 || w.visits%8==0 ? Action::Joint:Action::Hold;
        }
        windows.push_back({n,1});return Action::Single;
    }
};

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
bool required_m0(const Job& job,Node n) {
    if (n.z!=1) return false;
    return std::any_of(job.contacts.begin(),job.contacts.end(),[&](const Access& group) {
        return group.size()==1 && group.front().col==n.col && group.front().track==n.track;
    });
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
struct BranchCutCheck {
    const CutRows& occupied;
    int owner,width;
    unsigned& intercepts;
    CutWitness blockers;
    size_t failed_link=0;
    CutHistory* history=nullptr;
};

std::optional<NetRoute> route_job(const Tracks& tracks,const Job& job,
                                  const std::vector<std::size_t>& link_order,BranchCutCheck* check=nullptr) {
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
    for (auto link:link_order) {
        if (check) {check->blockers.clear();check->failed_link=link;}
        auto [i,j]=job.spanning_tree[link];
        auto src=parent[i],dst=parent[j];
        if (groups[src].virtual_pin || (!groups[dst].virtual_pin && groups[src].sites.size()<groups[dst].sites.size()))
            std::swap(src,dst);
        auto& source=groups[src]; auto& target=groups[dst];
        const bool to_port=target.virtual_pin;
        auto goal=[&](Node a){return to_port ? a.z==(tracks.n7 ? 3 : 5) : target.members.count(a)!=0;};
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
                        if (tracks.failures && !observed_pair) observed_pair=std::make_pair(*conflict,cut);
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
                if (path) break;
            }
        }
        if (!path) {
            if (tracks.failures) tracks.failures->add(job.name,i,j,tracks.expired() ? "deadline" :
                check && !check->blockers.empty() ? "row-cut-domain" :
                observed_pair ? "same-branch-cut" : "no-path",observed_pair);
            return std::nullopt;
        }
        if (to_port) {
            port=tracks.physical(path->back());
            source.add(path->back());
        } else for (Node a:target.sites) source.add(a);
        for (auto it=path->rbegin();it!=path->rend();++it) source.add(*it);
        in_use.insert(path->begin(),path->end());
        for (Node n:*path) if (n.z==0) terminals.insert(n);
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
                        return std::nullopt;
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
    }
    NetRoute result{job.name,{},{},port,true,std::move(branches)};
    for (Node n:terminals) result.terminals.push_back(tracks.physical(n));
    for (auto [a,b]:edges) result.edges.emplace_back(tracks.physical(a),tracks.physical(b));
    return result;
}

// Spatial chromosomes keep one complete route per connected net. A zero gene
// denotes a failed or ripped-up route. The pool shares identical geometries.
struct RoutedNet {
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

// A resource is overused when an actual vertex lies in another net's
// printed spacing halo. Two unoccupied, overlapping halos are harmless.
struct NegotiatedRoute {
    std::optional<NetRoute> route;
    std::vector<Node> used;
    std::vector<size_t> keepout;

    NegotiatedRoute()=default;
    NegotiatedRoute(NetRoute path,const Tracks& grid):route(std::move(path)) {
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
    void account(NegotiationCosts& costs,int change) const {
        for (size_t i:keepout) costs.demand[i]+=change;
    }
};

// Keep both original genes outside this transaction. The second tree is
// searched against the first tree's actual vertices, halos and cut domains.
using PairSolution=std::array<NetRoute,2>;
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
                    for (const auto& edge:result[side].edges) for (Point p:{edge.first,edge.second}) {
                        Node v{p.col,p.y/18,p.z};
                        Tracks::mark(shared.occupied,shared.index(v));shared.mark_keepout(shared.blocked,v);
                    }
                }
            }
        }
    return std::nullopt;
}

struct Congestion {
    std::set<Node> sites;
    std::vector<std::set<size_t>> neighbors;
    std::vector<size_t> active;
    size_t missing=0, pairs=0;
    Congestion(const Tracks& grid,const NegotiationCosts& costs,const std::vector<NegotiatedRoute>& routes)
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
    std::vector<size_t> compatible(const std::vector<NegotiatedRoute>& routes) const {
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
};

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

std::vector<NetRoute> pathfinder(Tracks grid,const std::vector<Job>& jobs,unsigned seed) {
    constexpr unsigned max_rounds=64;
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
            auto next=route_job(grid,jobs[i],links);
            // If a branch search fails, keep its previous tentative route.
            if (next) slot=NegotiatedRoute(std::move(*next),grid);
            slot.account(costs,1);
            ++rerouted;
        }
        Congestion congestion(grid,costs,routes);
        auto kept=congestion.compatible(routes);
        if (kept.size()>best_kept) {
            for (size_t i=0;i<count;++i) best[i]={jobs[i].name,{},{},{0,0,-1},false};
            for (size_t i:kept) best[i]=*routes[i].route;
            best_kept=kept.size();
        }
        if (trace) {
            std::cout<<"pf-round round="<<round<<" rerouted="<<rerouted<<" missing="<<congestion.missing
                     <<" pairs="<<congestion.pairs<<" sites="<<congestion.sites.size()<<" legal_open="<<count-kept.size()
                     <<" absent=";
            for (auto i:congestion.active) if (!routes[i].route) std::cout<<jobs[i].name<<',';
            std::cout<<" edges=";
            for (auto i:congestion.active) for (auto j:congestion.neighbors[i]) if (j>i)
                std::cout<<jobs[i].name<<':'<<jobs[j].name<<',';
            std::cout<<" locations=";
            for (auto n:congestion.sites) std::cout<<n.col<<':'<<n.track<<':'<<n.z<<',';
            std::cout<<'\n';
        }
        for (Node n:congestion.sites) ++costs.history[grid.index(n)];
        active=std::move(congestion.active);
    }
    verify_negotiated_routes(grid,best);
    return best;
}

class Population {
    Tracks grid;
    const std::vector<Job> jobs;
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
    unsigned joint_calls=0,joint_commits=0,joint_trials=0,held_swaps=0;
    std::vector<Tracks::Bits> compulsory_keepouts;
    // Many of a thousand candidates encounter precisely the same occupancy,
    // especially on NAND2. Cache both successes and failures of the inner search.
    std::map<std::vector<std::size_t>,std::size_t> attempts;
    using Signature = std::vector<std::array<int,6>>;
    std::vector<std::map<Signature,std::size_t>> interned;
    std::vector<std::size_t> net_ids;

    int roll(int inclusive_max) {
        return std::uniform_int_distribution<int>(0,inclusive_max)(rng);
    }
    double uniform() { return std::generate_canonical<double,53>(rng); }
    void occupy(Tracks& tracks,std::size_t id) const {
        tracks.reserve(pool[id-1].occupied,pool[id-1].keepout);
    }
    std::size_t store(std::size_t net,NetRoute route) {
        Signature signature;
        signature.push_back({route.pin.col,route.pin.y,route.pin.z,-1,-1,-1});
        for (const auto& branch:route.paths) {
            signature.push_back({-1,-1,-1,-1,-1,-1});
            for (std::size_t k=1;k<branch.size();++k) {
                const auto& a=branch[k-1]; const auto& b=branch[k];
                signature.push_back({a.col,a.y,a.z,b.col,b.y,b.z});
            }
        }
        auto [it,inserted]=interned[net].try_emplace(std::move(signature),pool.size()+1);
        if (!inserted) return it->second;
        RoutedNet entry{std::move(route),Tracks::Bits(grid.blocked.size()),Tracks::Bits(grid.blocked.size()),0};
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
        pool.push_back(std::move(entry));
        return it->second;
    }
    unsigned targeted_rips=0,cut_intercepts=0,cut_rips=0,tree_retries=0;
    std::map<std::tuple<size_t,size_t,Node>,unsigned> cut_hotspots;
    size_t landing(Node a) const { return grid.index({a.col,a.track,1}); }

    // A contact is lost even if a foreign M0 pad only shadows it. Charge
    // every candidate M0 vertex whose printed halo reaches this contact.
    std::vector<int> protect_landings(const Tracks& active,const Candidate& member,size_t net) const {
        std::vector<int> costs(active.node_count()/active.levels);
        for (size_t other:net_ids) if (other!=net && !member.genes[other]) {
            for (const auto& group:jobs[other].contacts) {
                size_t free=0;
                for (Node a:group) free+=!Tracks::has(active.blocked,landing(a));
                if (!free) continue;
                const int penalty=free==1 ? 4096 : 128/static_cast<int>(free)+1;
                for (Node a:group) if (!Tracks::has(active.blocked,landing(a)))
                    for (auto k:grid.halo({a.col,a.track,1},n7::NetRelation::Different))
                        costs[k/active.levels]=std::min(16384,costs[k/active.levels]+penalty);
            }
        }
        return costs;
    }
    void reroute(Candidate& member,std::optional<size_t> first=std::nullopt) {
        auto order=net_ids;
        shuffle_job(order);
        Tracks tracks=grid;
        for (auto id:member.genes) if (id) occupy(tracks,id);
        if (grid.physical_rows && grid.static_m0_protection) {
            std::vector<int> priority(jobs.size());
            for (auto net:order) if (!member.genes[net]) {
                for (const auto& group:jobs[net].contacts) {
                    int free=0;
                    for (Node a:group) free+=!Tracks::has(tracks.blocked,landing(a));
                    priority[net]+=12/std::max(1,free);
                }
            }
            std::stable_sort(order.begin(),order.end(),[&](auto a,auto b){return priority[a]>priority[b];});
        }
        // Retry the newly unblocked net first in either ordering mode.
        if (first) {
            auto target=std::find(order.begin(),order.end(),*first);
            std::rotate(order.begin(),target,std::next(target));
        }
        CutRows rows=compulsory;
        auto restore=[&] {
            tracks=grid;
            rows=compulsory;
            for (size_t i:net_ids) if (auto id=member.genes[i]) {
                occupy(tracks,id);
                record_cut_route(rows,pool[id-1].route,i);
            }
        };
        for (size_t i:net_ids) if (auto id=member.genes[i]) record_cut_route(rows,pool[id-1].route,i);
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
                record_cut_route(rows,pool[id-1].route,net);
            } else if (!repaired.count(net) && !tracks.expired()) {
                // Reopen the conflict site, let the failed net choose its route
                // first, then retry the displaced owner away from its old site.
                auto excluded=repaired;
                while (auto victim=cut_victim(blockers,net,member.genes,excluded,jobs)) {
                    auto [owner,node]=*victim;
                    excluded.insert(owner);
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
            cost+=pool[id-1].wire_cost;
        }
        if (grid.n7 && !grid.physical_rows) {
            std::vector<const NetRoute*> owners;
            for (auto id : member.genes) if (id) owners.push_back(&pool[id-1].route);
            const auto plan=n7::plan_cuts(owners,n7::x(grid.last)+n7::pitch,grid.stagger);
            cost+=1000LL*plan.violations+plan.cuts.size();
            if (grid.plan_contacts) {
                cost+=1000LL*n7::contact_window(owners,grid.last,grid.bridge).conflicts;
                if (!n7::diffusion_vias_colorable(owners)) cost+=1000;
            }
        }
        int landing_errors=0;
        if (grid.devices_layout && connected==jobs.size()) {
            std::vector<NetRoute> routes;
            for (auto id:member.genes) routes.push_back(pool[id-1].route);
            for (int r=0;r<grid.physical_rows;++r) {
                auto row=n7::row_view(*grid.devices_layout,r);
                auto nets=n7::device_access(routes,r);
                std::vector<const NetRoute*> owners;
                for (const auto& net:nets) owners.push_back(&net);
                landing_errors+=n7::native_cuts(owners,n7::width(row),n7::exposed_b_edge(r,grid.physical_rows)).violations;
                landing_errors+=!n7::contacts_clear(row,nets);
                if (row.plan_contacts) landing_errors+=n7::contact_window(owners,n7::last_column(row),row.md_bridge).conflicts;
            }
        }
        member.fitness=2.0*connected/member.genes.size()+(landing_errors ? -0.125*landing_errors/(1.0+landing_errors):1.0/(1.0+cost));
    }
    // Revisit recurrent conflicts on the best surviving geometries. During
    // crossover a pair's old owner and the surrounding obstacles may both
    // have changed since its last transaction.
    void finish_pairs(std::vector<Candidate>& population) {
        if (pair_windows.pairs.empty() || grid.expired()) return;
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
                    Tracks::has(pool[member.genes[b]-1].occupied,grid.index(w.center)))
                    windows.emplace_back(w.visits,a,b,w.center);
            }
            for (size_t a:net_ids) if (!member.genes[a]) for (const auto& terminals:jobs[a].contacts) {
                std::vector<std::pair<size_t,Node>> walls;
                bool sealed=true;
                for (Node n:terminals) {
                    auto k=landing(n);
                    bool open=true;
                    for (size_t b:net_ids) if (member.genes[b]) {
                        const auto& line=pool[member.genes[b]-1];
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
                if (member.genes[a] || !Tracks::has(pool[member.genes[b]-1].occupied,grid.index(site))) continue;
                auto tracks=grid;
                CutRows rows=compulsory;
                for (auto net:net_ids) if (net!=b && member.genes[net]) {
                    occupy(tracks,member.genes[net]);
                    record_cut_route(rows,pool[member.genes[net]-1].route,net);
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
                const auto& net=pool[id-1];
                if (region.hits(net.route)) continue;
                bool conflict=false;
                for (std::size_t k=0;k<net.occupied.size();++k)
                    if (net.occupied[k]&reserved.blocked[k]) {conflict=true;break;}
                if (conflict) continue;
                if (!rows.empty()) {
                    auto proposed=rows;
                    record_cut_route(proposed,net.route,i);
                    for (const auto& row:proposed)
                        if (!n7::cut_conflict(row,n7::x(grid.last)+n7::pitch).empty()) {conflict=true;break;}
                    if (conflict) {++cut_intercepts;continue;}
                    rows=std::move(proposed);
                }
                result.genes[i]=id; occupy(reserved,id);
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
                            if (Tracks::has(pool[id-1].keepout,landing(a))) owners.push_back(other);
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
                reroute(member,first);
                return;
            }
        }
        int a=roll(grid.last+1), b=roll(grid.last+1);
        int c=roll(grid.top+1)*18, d=roll(grid.top+1)*18;
        Region cut{std::min(a,b),std::min(c,d),std::max(a,b),std::max(c,d)};
        for (auto& id:member.genes)
            if (id && cut.hits(pool[id-1].route)) id=0;
        reroute(member);
    }
public:
    Population(Tracks tracks,std::vector<Job> requested,unsigned long seed)
        : grid(std::move(tracks)),jobs(std::move(requested)),rng(seed),worker_seeds(seed),
          cut_history(grid.physical_rows ? grid.node_count():0),
          interned(jobs.size()),net_ids(jobs.size()) {
        for (const auto& job:jobs) for (const auto& group:job.contacts) for (Node a:group)
            Tracks::mark(grid.devices,grid.index({a.col,a.track,0}));
        std::iota(net_ids.begin(),net_ids.end(),0);
        compulsory.resize(grid.physical_rows);
        if (grid.physical_rows) {
            grid.cut_prices=&cut_history.prices;
            // A one-site physical terminal must own its M0 pad in every
            // completed tree. Include it before a different net takes a cut
            // or biased via that makes this future terminal impossible.
            std::map<Node,std::set<size_t>> anchors;
            for (size_t i:net_ids) for (const auto& group:jobs[i].contacts) if (group.size()==1) {
                auto n=group.front();anchors[{n.col,n.track,1}].insert(i);
            }
            compulsory_keepouts.assign(net_ids.size(),Tracks::Bits(grid.blocked.size()));
            for (const auto& [n,owners]:anchors) if (owners.size()==1) {
                size_t owner=*owners.begin();
                record_cut_node(compulsory,n,owner);
                for (size_t i:net_ids) if (i!=owner) grid.mark_keepout(compulsory_keepouts[i],n);
            }
        }
    }
    std::vector<NetRoute> run(bool probe,bool* exhausted=nullptr) {
        if (jobs.empty()) return {};
        // main 0x415fe3, GARouter::run 0x46fa10. The original dispatches
        // population tasks to workers; serial evaluation makes a seed repeatable.
        const std::size_t population_size=grid.physical_rows ? 16 : probe ? 48 : 1000;
        const int max_generations=grid.physical_rows ? 12 : probe ? 1 : 5000;
        std::vector<Candidate> population(population_size,
                                         Candidate{std::vector<std::size_t>(jobs.size())});
        for (auto& member:population) reroute(member);
        double mutation_probability=0.1;
        for (int generation=1;generation<=max_generations && !grid.expired();++generation) {
            if (!probe) std::cout<<"Generation "<<generation<<'\n';
            std::vector<double> cumulative;
            double sum=0;
            for (const auto& member:population) cumulative.push_back(sum+=member.fitness);
            auto select=[&]() -> const Candidate& {
                auto it=std::lower_bound(cumulative.begin(),cumulative.end(),uniform()*sum);
                return population[static_cast<std::size_t>(it-cumulative.begin())];
            };
            std::vector<Candidate> offspring;
            offspring.reserve(population_size);
            while (offspring.size()<population_size) {
                const auto& p=select();
                const auto& q=select();
                Region lo{0,0,grid.last+1,18*(grid.top+1)},hi=lo;
                if (roll(1)) lo.x1=hi.x0=roll(grid.last+1);
                else lo.y1=hi.y0=roll(grid.top+1)*18;
                auto a=child(p,lo,q,hi);
                auto b=child(q,hi,p,lo);
                mutate(a,mutation_probability); mutate(b,mutation_probability);
                offspring.push_back(std::move(a)); offspring.push_back(std::move(b));
            }
            population.insert(population.end(),std::make_move_iterator(offspring.begin()),
                              std::make_move_iterator(offspring.end()));
            std::sort(population.begin(),population.end(),
                             [](const Candidate& a,const Candidate& b){return a.fitness>b.fitness;});
            population.resize(population_size);
            double average=0;
            for (const auto& c:population) average+=c.fitness;
            average/=population_size;
            const double best=population.front().fitness;
            if (!probe) std::cout<<"Best fitness: "<<best<<", Average fitness: "<<average<<'\n';
            if (exhausted && generation==max_generations) *exhausted=true;
            if ((!exhausted || std::all_of(population.front().genes.begin(),population.front().genes.end(),
                                          [](auto id){return id!=0;})) &&
                (best>=2 || std::abs(best-average)<1e-6)) break;
            mutation_probability=std::pow(10.0,2*(average/best-1));
        }
        if (grid.physical_rows) std::stable_sort(population.begin(),population.end(),[](const Candidate& a,const Candidate& b) {return a.fitness>b.fitness;});
        if (grid.physical_rows && population.front().fitness<2) finish_pairs(population);
        if (grid.physical_rows)
            std::cout<<"incremental-cuts intercepts="<<cut_intercepts<<" directed_rips="<<cut_rips<<" tree_retries="<<tree_retries
                     <<" held_swaps="<<held_swaps<<" joint_calls="<<joint_calls<<" joint_trials="<<joint_trials
                     <<" joint_commits="<<joint_commits<<" price_updates="<<cut_history.updates<<'\n';
        if (grid.physical_rows && grid.failures) {
            std::map<Node,unsigned> site_rips;
            unsigned peak_site=0,peak_directed=0;
            for (const auto& [key,count]:cut_hotspots) {
                auto& total=site_rips[std::get<2>(key)];
                total+=count;peak_site=std::max(peak_site,total);
                peak_directed=std::max(peak_directed,count);
            }
            std::cout<<"cut-rip-peaks site="<<peak_site<<" directed="<<peak_directed<<'\n';
            std::vector<std::pair<unsigned,std::tuple<size_t,size_t,Node>>> hotspots;
            for (auto [key,count]:cut_hotspots) hotspots.push_back({count,key});
            std::sort(hotspots.rbegin(),hotspots.rend());
            for (size_t i=0;i<std::min<size_t>(5,hotspots.size());++i) {
                auto [request,owner,n]=hotspots[i].second;
                std::cout<<"cut-rip-site request="<<jobs[request].name<<" owner="<<jobs[owner].name
                         <<" layer="<<(n.z==2 ? "VIA0":"M0")<<" x_nm="<<n7::x(n.col)/2.
                         <<" y_nm="<<n7::y(n.track)/2.<<" count="<<hotspots[i].first<<'\n';
            }
            const auto& best=population.front();
            std::cout<<"targeted-rip owners="<<targeted_rips<<'\n';
            for (size_t net:net_ids) {
                int sealed=0;
                for (const auto& group:jobs[net].contacts) {
                    bool open=false;
                    for (Node a:group) {
                        bool blocked=false;
                        for (size_t other:net_ids) if (other!=net && best.genes[other])
                            blocked|=Tracks::has(pool[best.genes[other]-1].keepout,landing(a));
                        if (!blocked) {open=true;break;}
                    }
                    sealed+=!open;
                }
                std::cout<<"landing-snapshot net="<<jobs[net].name<<" connected="<<bool(best.genes[net])
                         <<" sealed_groups="<<sealed<<" groups="<<jobs[net].contacts.size()<<'\n';
            }
        }
        std::vector<NetRoute> result;
        for (auto i:net_ids) {
            const auto id=population.front().genes[i];
            if (id) result.push_back(pool[id-1].route);
            else result.push_back({jobs[i].name,{},{},{0,0,-1},false});
        }
        if (grid.physical_rows && grid.devices_layout) {
            size_t connected=std::count_if(result.begin(),result.end(),[](const NetRoute& net){return net.connected;});
            for (int r=0;r<grid.physical_rows;++r) {
                auto row=n7::row_view(*grid.devices_layout,r);
                auto nets=n7::device_access(result,r);
                std::vector<const NetRoute*> owners;
                for (const auto& net:nets) owners.push_back(&net);
                auto plan=n7::native_cuts(owners,n7::width(row),n7::exposed_b_edge(r,grid.physical_rows));
                std::cout<<"population-row row="<<r<<" connected="<<connected<<" jobs="<<jobs.size()
                         <<" contacts_clear="<<n7::contacts_clear(row,nets)<<" native_cuts="<<!plan.violations<<'\n';
                if (grid.failures && connected==jobs.size()) {
                    CutRows rows(grid.physical_rows);
                    for (size_t i:net_ids) record_cut_route(rows,result[i],i);
                    for (const auto& [t,axis]:rows[r]) for (const auto& [c,site]:axis)
                        std::cout<<"cut-site row="<<r<<" track="<<t<<" col="<<c<<" via="<<site.via
                                 <<" net="<<jobs[site.owner].name<<'\n';
                }
            }
        }
        return result;
    }
};
}

static std::vector<NetRoute> search_routes(const Cell& cell,const Placement& placement,const Config& config,bool probe,unsigned variant=0,const std::vector<Job>* assigned=nullptr) {
    if (config.rows<1 || config.rows>(std::numeric_limits<int>::max()-36)/216 ||
        placement.width<0 || placement.width>(std::numeric_limits<int>::max()-54)/27)
        throw std::overflow_error("routing grid dimensions outside supported range");
    auto seed=static_cast<unsigned long>(std::chrono::system_clock::now().time_since_epoch().count());
    if (const char* replay=std::getenv("STDGEN_SEED")) {
        std::string token(replay);
        if (token.empty() || token.find_first_not_of("0123456789")!=std::string::npos)
            throw std::runtime_error("STDGEN_SEED must be an unsigned integer");
        seed=std::stoul(token);
    }
    seed+=variant;
    if (!probe) std::cout<<"GA seed: "<<seed<<'\n';
    const bool h240=config.technology=="tsmc7-h240-p57-svt";
    Tracks tracks(h240 ? n7::last_column(placement) : placement.width,config.cpp/2,config.rows,h240);
    tracks.m2_jumps=placement.m2_jumps;
    tracks.jump_track=placement.jump_track;
    tracks.stagger=placement.flexible_contacts;
    tracks.bridge=placement.md_bridge;
    tracks.plan_contacts=placement.plan_contacts;
    Population ga(std::move(tracks),assigned ? *assigned : build_jobs(cell,placement,config),seed);
    return ga.run(probe);
}
std::vector<NetRoute> route(const Cell& cell,const Placement& placement,const Config& config) {
    return search_routes(cell,placement,config,false);
}
// Build all terminal sets before any signal is routed. Include a local
// singleton when that net recurs elsewhere, even if it is not a cell pin.
static n7::SatGrid sat_grid(Tracks& grid,const std::vector<Job>& jobs,const Placement& p) {
    n7::SatGrid out{};
    out.rows=grid.physical_rows;out.width=n7::width(p);out.last_column=grid.last;out.plan_contacts=p.plan_contacts;
    std::set<Node> seen;
    std::vector<Node> pending;
    for (const Job& job:jobs) {
        n7::SatGrid::Net net{job.name,job.external,{}};
        for (const auto& group:job.contacts) {
            net.groups.emplace_back();
            for (Node a:group) {
                a.z=0;
                if (Tracks::has(grid.blocked,grid.index(a))) continue;
                Tracks::mark(grid.devices,grid.index(a));
                net.groups.back().push_back(grid.index(a));
                if (seen.insert(a).second) pending.push_back(a);
            }
        }
        out.nets.push_back(std::move(net));
    }
    std::set<std::pair<int,int>> edges;
    auto edge=[&](Node a,Node b) {
        int i=grid.index(a),j=grid.index(b);edges.emplace(std::min(i,j),std::max(i,j));
    };
    for (size_t i=0;i<pending.size();++i) {
        auto a=pending[i];
        for (Node b:grid.neighbors(a)) {
            if (Tracks::has(grid.blocked,grid.index(b))) continue;
            if (std::abs(a.z-b.z)==2) {
                Node cut{a.col,a.track,(a.z+b.z)/2};
                seen.insert(cut);edge(a,cut);edge(cut,b);
            } else edge(a,b);
            if (seen.insert(b).second) pending.push_back(b);
        }
    }
    out.edges.assign(edges.begin(),edges.end());
    if (grid.cpo_pairs) for (auto pair:*grid.cpo_pairs)
        out.cpo_pairs.push_back(pair);
    for (auto a:seen) out.sites.emplace(grid.index(a),n7::SatGrid::Site{grid.physical(a),
        n7::footprint(a.col,a.track,a.z,out.width,out.rows*n7::height)});
    for (auto a:seen) {
        int i=grid.index(a);
        for (auto j:grid.halo(a,n7::NetRelation::Different)) {
            if (int(j)<=i || !out.sites.count(j)) continue;
            auto b=out.sites.at(j).point;
            bool same=a.z==0 || ((a.z==2 || a.z==4) && grid.geometry_conflict(a,{b.col,b.y/18,b.z},n7::NetRelation::Same));
            out.conflicts.push_back({i,int(j),1,int(same)});
        }
    }
    return out;
}
// Use the same union of strapped MD terminals and their outer/inner landing
// choices as the planned multirow router. A mixed MP/MD terminal may escape
// through a PO component in another row, so it imposes no mandatory MD here.
std::vector<n7::DiffusionGroup> n7::block_diffusions(const Cell& cell,const Placement& block,const Config& cfg) {
    auto row=block;
    row.plan_contacts=row.gate_strap_access=true;
    Config one=cfg;
    one.rows=1;
    std::set<std::string> members,present,external(cell.pins.begin(),cell.pins.end());
    for (auto band:{&row.n,&row.p}) for (const auto& d:*band) {
        members.insert(d.fet.name);
        present.insert({d.fet.gate,d.fet.source,d.fet.drain});
    }
    for (const auto& d:cell.devices) if (!members.count(d.name))
        external.insert({d.gate,d.source,d.drain});
    Cell local{cell.name,{},{}};
    std::set_intersection(present.begin(),present.end(),external.begin(),external.end(),
                          std::back_inserter(local.pins));
    std::vector<DiffusionGroup> out;
    for (const auto& job:build_jobs(local,row,one,false)) {
        if (rail(job.name)) continue;
        for (const auto& group:job.contacts) {
            if (std::any_of(group.begin(),group.end(),[](Node n){return n.col%2;})) continue;
            DiffusionGroup g{job.name,{}};
            for (auto n:group) g.sites.emplace_back(n.col,n.track);
            out.push_back(std::move(g));
        }
    }
    return out;
}
struct n7::RowRouteInputs {
    RowGeometry devices;
    std::vector<Job> jobs;
    std::vector<CpoEndpoint> endpoints;
};

static bool mandatory_double_mp(const n7::CpoEndpoint& end,const std::vector<Job>& jobs) {
    std::array<bool,2> forced{!end.mp[0].empty(),!end.mp[1].empty()};
    for (const auto& job:jobs) for (const auto& group:job.contacts) {
        if (group.empty()) continue;
        const int side=end.side(n7::y(group.front().track));
        if (side>=0 && std::all_of(group.begin(),group.end(),[&](Node n){
            return n.col%2 && n7::x(n.col)==end.axis && end.side(n7::y(n.track))==side;
        })) forced[side]=true;
    }
    return forced[0] && forced[1];
}

std::shared_ptr<const n7::RowRouteInputs> n7::prepare_row_route(const Cell& cell,const Placement& p,const Config& cfg,bool& cpo_rejected) {
    cpo_rejected=false;
    auto inputs=std::make_shared<RowRouteInputs>();
    Config one=cfg;one.rows=1;
    Cell local=cell;
    std::set<std::string> pins(cell.pins.begin(),cell.pins.end());
    std::map<std::string,std::vector<Access>> all;
    for (int r=0;r<cfg.rows;++r) {
        auto row=n7::row_view(p,r);
        local.pins.clear();
        std::set<std::string> present;
        for (const auto* band:{&row.p,&row.n}) for (auto& d:*band)
            present.insert({d.fet.source,d.fet.drain,d.fet.gate});
        local.pins.assign(present.begin(),present.end());
        if (!n7::supply_gates_connected(row)) return {};
        for (auto job:build_jobs(local,row,one,false)) {
            if (n7::rail(job.name)) {
                // This group has its own physical rail anchor, not a global signal port.
                job.name+="@"+std::to_string(r)+":"+std::to_string(all.size());
            }
            for (auto sites:job.contacts) {
                if (sites.empty()) return {};
                for (auto& n:sites) n.track=n7::global_track(r,n.track);
                all[job.name].push_back(std::move(sites));
            }
        }
    }
    // Build PO components on the same row transforms and cut windows as GDS.
    auto& devices=inputs->devices;
    auto windows=gate_windows(p,cfg.rows);
    for (int r=0;r<cfg.rows;++r) {
        RowGeometry local_geometry;
        draw(local_geometry,row_view(p,r),{});
        append_device_row(devices,local_geometry,r,windows,p.fixed_cpo);
    }
    for (auto& [name,groups]:all) {
        using Domain=std::tuple<int,int,int>;
        std::map<Domain,size_t> first;
        std::vector<size_t> parents(groups.size());
        std::iota(parents.begin(),parents.end(),0);
        auto root=[&](size_t i){while (parents[i]!=i) i=parents[i];return i;};
        for (size_t i=0;i<groups.size();++i) {
            std::set<Domain> domains;
            for (auto n:groups[i]) if (n.col%2) {
                for (auto [lo,hi]:conducting_spans(devices,17,x(n.col)))
                    if (lo<y(n.track) && y(n.track)<hi) domains.emplace(n.col,lo,hi);
            }
            Access expanded;
            for (auto n:groups[i]) if (!(n.col%2)) expanded.push_back(n);
            for (auto domain:domains) {
                auto [col,lo,hi]=domain;
                // PO.L.4 limits continuous active poly to 10,000 nm.
                if (hi-lo>20000) return {};
                auto [it,fresh]=first.emplace(domain,i);
                if (!fresh) parents[root(i)]=root(it->second);
                for (int t=2;t<12*cfg.rows;t+=2) {
                    int cy=y(t);
                    if (!signal_track(t) || cy<=lo || cy>=hi) continue;
                    // A selected split-row contact displaces its local mid-row
                    // CPO by 8 nm. The final printed contour is checked again.
                    int a=lo,b=hi;
                    int mid=t/12*height+height/2;
                    if (p.fixed_cpo.empty() && a==mid+16) a-=16;
                    if (p.fixed_cpo.empty() && b==mid-16) b+=16;
                    if (cy-a>=40 && b-cy>=40 && mp_clear(devices,x(col),cy))
                        expanded.push_back({col,t,1});
                }
            }
            groups[i]=std::move(expanded);
        }
        std::map<size_t,Access> merged;
        for (size_t i=0;i<groups.size();++i) {
            auto& g=merged[root(i)];g.insert(g.end(),groups[i].begin(),groups[i].end());
        }
        groups.clear();
        for (auto& [_,sites]:merged) {
            std::sort(sites.begin(),sites.end());
            sites.erase(std::unique(sites.begin(),sites.end()),sites.end());
            if (sites.empty()) return {};
            groups.push_back(std::move(sites));
        }
    }
    auto& jobs=inputs->jobs;
    for (auto& [name,groups]:all) if (groups.size()>1 || pins.count(name)) {
        jobs.push_back({name,std::move(groups),bool(pins.count(name)),{}});
        make_spanning_tree(jobs.back());
    }
    for (const auto& name:pins)
        if (!n7::rail(name) && name!="VBB" && name!="VPP" && !all.count(name)) return {};
    inputs->endpoints=cpo_endpoints(devices,p);
    for (const auto& end:inputs->endpoints) if (mandatory_double_mp(end,jobs)) {
        cpo_rejected=true;
        std::cout<<"CPO.R.7 mandatory double MP axis_nm="<<end.axis/2.0<<" cut_y_nm="<<end.cut_y/2.0<<std::endl;
        return {};
    }
    return inputs;
}
std::vector<NetRoute> n7::route_whole(const Cell& cell,const Placement& p,const Config& cfg,unsigned seed,std::chrono::steady_clock::time_point deadline,SatRoute* fallback,bool* exhausted,bool* cpo_rejected,std::shared_ptr<const RowRouteInputs> prepared) {
    if (!prepared) {
        bool rejected=false;
        prepared=prepare_row_route(cell,p,cfg,rejected);
        if (cpo_rejected) *cpo_rejected=rejected;
        if (!prepared) {
            if (rejected && fallback) {fallback->status=SatStatus::Unsat;fallback->detail="mandatory double MP";}
            return {};
        }
    }
    const auto& devices=prepared->devices;
    const auto& jobs=prepared->jobs;
    Tracks grid(n7::last_column(p),cfg.cpp/2,cfg.rows,true,cfg.max_metal_layer);
    grid.static_m0_protection=cfg.static_m0_protection;
    grid.variable_via0=!cfg.negotiated_routing;
    grid.deadline=deadline;
    grid.devices_layout=&p;
    // Protect both M2 ends at a mirrored boundary. A usable VIA1/VIA2
    // landing needs 40 nm from its centre to the M2 end.
    for (int z:{4,6}) {
        if (z>=grid.levels) continue;
        for (int c=0;c<=grid.last;c+=2) {
            auto cut=n7::footprint(c,0,z,n7::width(p),cfg.rows*n7::height);
            int center=(cut.left+cut.right)/2;
            if (n7::width(p)>=2*(184+n7::m2_side_clearance) &&
                std::min(center,n7::width(p)-center)>=n7::m2_side_clearance+80) continue;
            for (int t=0;t<=grid.top;t+=2) Tracks::mark(grid.blocked,grid.index({c,t,z}));
        }
    }
    if (grid.levels>5) for (int c=0;c<=grid.last;++c) {
        const auto pad=n7::footprint(c,0,5,n7::width(p),cfg.rows*n7::height);
        if (!n7::m2_inside_sides(pad,n7::width(p)))
            for (int t=0;t<=grid.top;++t) Tracks::mark(grid.blocked,grid.index({c,t,5}));
    }
    for (int t=0;t<=grid.top;++t) {
        int cy=n7::y(t),h=cfg.rows*n7::height;
        for (int c=0;c<=grid.last;c+=2) {
            if (cy<120 || cy>h-120) {
                Tracks::mark(grid.blocked,grid.index({c,t,2}));
                if (grid.levels>4) Tracks::mark(grid.blocked,grid.index({c,t,4}));
            }
        }
    }
    for (auto& job:jobs) for (auto& group:job.contacts) for (Node n:group) {
        auto contact=n7::footprint(n.col,n.track,0,n7::width(p),cfg.rows*n7::height);
        for (auto fixed:devices.boxes) if (fixed.layer==179 && fixed.mask==270 &&
            n7::track_conflict(contact,fixed)) Tracks::mark(grid.blocked,grid.index({n.col,n.track,0}));
    }
    auto pairs=std::make_shared<std::set<std::pair<int,int>>>();
    for (const auto& e:prepared->endpoints) {
        std::array<std::set<int>,2> choices;
        for (const auto& job:jobs) for (const auto& group:job.contacts) for (Node n:group) {
            if (n7::x(n.col)!=e.axis || !(n.col%2)) continue;
            int side=e.side(n7::y(n.track));
            if (side<0) continue;
            int v=grid.index({n.col,n.track,0});
            if (!e.mp[1-side].empty()) Tracks::mark(grid.blocked,v);
            else choices[side].insert(v);
        }
        for (int a:choices[0]) for (int b:choices[1]) pairs->emplace(std::minmax(a,b));
    }
    if (!pairs->empty()) grid.cpo_pairs=pairs;
    BranchFailures failures;
    if (std::getenv("STDGEN_TRACE_BRANCH_FAILURES")) grid.failures=&failures;
    if (grid.failures) for (const auto& job:jobs) {
        std::cout<<"branch-terminals net="<<job.name<<" groups_nm=";
        for (const auto& group:job.contacts) {
            for (size_t i=0;i<group.size();++i) {
                if (i) std::cout<<'|';
                std::cout<<n7::x(group[i].col)/2.0<<','<<n7::y(group[i].track)/2.0;
            }
            std::cout<<';';
        }
        if (job.external) std::cout<<"PORT";
        std::cout<<'\n';
    }
    const int w=n7::width(p), h=cfg.rows*n7::height;
    std::vector<NetRoute> result;
    if (fallback) {
        *fallback=solve_sat(sat_grid(grid,jobs,p),deadline);
        if (fallback->status==SatStatus::Sat) return std::move(fallback->tracks);
        return {};
    }
    if (cfg.negotiated_routing) {
        // Ordinary VIA0 must clear the two external boundaries even during negotiation.
        for (int t=0;t<=grid.top;t+=2) {
            const auto via=n7::footprint(0,t,2,w,h);
            if (via.bottom>=100 && via.top<=h-100) continue;
            for (int c=0;c<=grid.last;c+=2) Tracks::mark(grid.blocked,grid.index({c,t,2}));
        }
        result=pathfinder(std::move(grid),jobs,seed);
    } else {
        Population population(std::move(grid),jobs,seed);
        result=population.run(true,exhausted);
    }
    for (const auto& [key,sample]:failures.edges) {
        const auto& [net,i,j,reason]=key;
        std::cout<<"branch-failure net="<<net<<" edge="<<i<<","<<j<<" reason="<<reason
                 <<" count="<<sample.count;
        if (sample.cuts) for (Node node:{sample.cuts->first,sample.cuts->second}) {
            auto box=n7::footprint(node.col,node.track,node.z,w,h);
            std::cout<<" cut="<<box.layer<<","<<box.mask<<","<<(box.left+box.right)/4.0
                     <<","<<(box.bottom+box.top)/4.0;
        }
        std::cout<<'\n';
    }
    return result;
}
struct ByJumpsAndAccess {
    bool operator()(const n7::AccessScore& a,const n7::AccessScore& b) const {
        return std::tie(a[1],a[0],a[2],a[3],a[4])<std::tie(b[1],b[0],b[2],b[3],b[4]);
    }
};
using WidthChoices=std::map<int,std::multimap<n7::AccessScore,H240Candidate,ByJumpsAndAccess>>;

static void remember_route(WidthChoices& feasible,const Placement& p,
                       const std::vector<NetRoute>& r,const n7::AccessScore& score) {
    if (!n7::contacts_clear(p,r)) return;
    auto& choices=feasible[n7::width(p)];

    auto [begin,end]=choices.equal_range(score);
    for (auto it=begin;it!=end;++it) {
        const auto& existing=it->second;
        const auto& q=existing.placement;
        auto geometry=[](const Placement& a) {
            return std::tie(a.md_bridge,a.bridge_source_n,a.bridge_source_p,a.gap_strap,
                            a.m2_jumps,a.flexible_contacts,a.plan_contacts,a.inner_access_col,a.inner_access_track);
        };
        auto same_row=[](const auto& a,const auto& b) {
            return std::equal(a.begin(),a.end(),b.begin(),b.end(),[](const Placed& x,const Placed& y) {
                return x.fet.name==y.fet.name && x.x==y.x && x.flipped==y.flipped;
            });
        };
        if (geometry(q)!=geometry(p) || existing.routes.size()!=r.size() ||
            !same_row(q.n,p.n) || !same_row(q.p,p.p)) continue;
        bool same=true;
        for (size_t i=0;same && i<r.size();++i) {
            const auto& a=existing.routes[i];const auto& b=r[i];
            auto point=[](const Point& u,const Point& v){return u.col==v.col && u.y==v.y && u.z==v.z;};
            same=a.name==b.name && point(a.pin,b.pin) && a.edges.size()==b.edges.size()
                && std::equal(a.terminals.begin(),a.terminals.end(),b.terminals.begin(),b.terminals.end(),point)
                && std::equal(a.edges.begin(),a.edges.end(),b.edges.begin(),[&](const auto& u,const auto& v){
                    return point(u.first,v.first) && point(u.second,v.second);
                });
        }
        if (same) return;
    }
    choices.emplace(score,H240Candidate{p,r,score[1]});
}

static std::vector<Placement> contact_variants(const Placement& order) {
    auto low=row_columns(order.n,0,true),high=row_columns(order.p,0,true);
    std::vector<Placement> variants;
    Placement base=order;
    base.flexible_contacts=true;
    base.plan_contacts=true;
    base.gate_strap_access=true;
    for (int c=2;c<order.width;c+=2) {
        if (low.count(c) && high.count(c) && low.at(c).first!=high.at(c).first) continue;
        for (int nc:{c-2,c,c+2}) for (int pc:{c-2,c,c+2}) {
            if (low.count(c)!=(nc==c) || high.count(c)!=(pc==c)) continue;
            if (!low.count(nc) || !high.count(pc)) continue;
            const auto& net=low.at(nc).first;
            if (net=="VSS" || net=="VDD" || net!=high.at(pc).first) continue;
            if (nc!=c && high.count((nc+c)/2) && high.at((nc+c)/2).first!=net) continue;
            if (pc!=c && low.count((pc+c)/2) && low.at((pc+c)/2).first!=net) continue;
            auto joined=base;
            joined.md_bridge=c;
            joined.bridge_source_n=nc;
            joined.bridge_source_p=pc;
            variants.push_back(std::move(joined));
        }
    }
    std::array<std::vector<int>,2> gaps;
    for (int top=0;top<2;++top) {
        const auto& row=top ? high : low;
        for (int c=2;c<order.width;c+=2)
            if (!row.count(c) && row.count(c-2) && row.count(c+2) &&
                row.at(c-2).first==row.at(c+2).first &&
                row.at(c-2).first!="VDD" && row.at(c-2).first!="VSS") gaps[top].push_back(c);
        gaps[top].push_back(-1);
    }
    for (int n:gaps[0]) for (int p:gaps[1]) {
        auto joined=base;
        joined.gap_strap={n,p};
        variants.push_back(std::move(joined));
    }
    return variants;
}

// Choose a contact track for every mandatory gate before growing any M0
// branches. A mixed diffusion/gate group (a local strap) keeps its options;
// its actual contacts are checked again with the completed route.
template<class Evaluate>
static void route_gate_patterns(const Cell& cell, Placement p,const Config& cfg,Evaluate&& evaluate,int quota) {
    auto jobs=build_jobs(cell,p,cfg);
    std::map<int,int> allowed;
    for (const auto& job:jobs) for (const auto& group:job.contacts) {
        if (group.empty()) return;
        int col=group.front().col,mask=0;
        if (!(col%2)) continue;
        for (auto node:group) {
            if (node.col!=col || (node.track!=4 && node.track!=6)) {mask=0;break;}
            mask|=1<<(node.track/2);
        }
        if (!mask) continue;
        if (!allowed.emplace(col,mask).second) return; // one tap per split gate column
    }
    const n7::GateContext context(p);
    std::vector<std::pair<int,int>> columns(allowed.begin(),allowed.end());
    n7::GateSites pattern;
    unsigned examined=0;
    int emitted=0;
    auto choose=[&](auto&& self,size_t i)->void {
        if (emitted>=quota || ++examined>4096) return;
        if (i<columns.size()) {
            auto [col,mask]=columns[i];
            int preferred=(i%2) ? 4 : 6;
            for (int t:{preferred,10-preferred}) if (mask&(1<<(t/2))) {
                pattern.emplace_back(col,t);
                if (context.valid(pattern,false)) self(self,i+1);
                pattern.pop_back();
            }
            return;
        }
        if (!context.valid(pattern)) return;
        auto fixed=jobs;
        for (auto& job:fixed) {
            for (auto& group:job.contacts) {
                group.erase(std::remove_if(group.begin(),group.end(),[&](auto n) {
                    auto pos=std::lower_bound(pattern.begin(),pattern.end(),std::make_pair(n.col,0));
                    return pos!=pattern.end() && pos->first==n.col && pos->second!=n.track;
                }),group.end());
                if (group.empty()) return;
            }
            job.spanning_tree.clear();make_spanning_tree(job);
        }
        ++emitted;
        p.m2_jumps=false;
        auto trunk=n7::route_trunks(p,fixed);
        if (trunk) evaluate(p,std::move(*trunk));
        for (int track:{-1,2,8,4,6}) {
            p.m2_jumps=track>=0;p.jump_track=std::max(0,track);
            for (unsigned seed=0;seed<2;++seed)
                evaluate(p,search_routes(cell,p,cfg,true,seed,&fixed));
        }
    };
    choose(choose,0);
}

template<class Evaluate>
static void search_widths(const Cell& cell,const Config& config,int ceiling,
                          const WidthChoices& feasible,Evaluate&& evaluate) {
    int lower=n7::diffusion_lower_bound(cell);
    // The preceding probes supply an upper bound. Revisit compact orders even
    // when the first electrically clean placement had excellent pin access.

    int upper=feasible.empty() ? ceiling : feasible.begin()->first;
    std::map<int,std::pair<int,int>> audit;
    if (feasible.empty() || upper>lower || feasible.begin()->second.begin()->first[1]>0) {
        auto orders=n7::island_orders(cell,true);
        for (int budget=lower;budget<=ceiling;budget+=n7::pitch) {
            auto paired=n7::paired_trails(cell,budget/n7::pitch);
            auto staggered=n7::staggered_trails(cell,budget/n7::pitch);
            paired.insert(paired.end(),std::make_move_iterator(staggered.begin()),std::make_move_iterator(staggered.end()));
            orders.insert(orders.end(),std::make_move_iterator(paired.begin()),std::make_move_iterator(paired.end()));
        }
        const auto unpadded=orders.size();
        for (size_t i=0;i<unpadded;++i) {
            if (n7::width(orders[i])+n7::pitch>ceiling) continue;
            auto shifted=orders[i];
            shifted.extra_routing_site=true;
            orders.push_back(shifted);
            shifted.extra_routing_site=false;
            for (auto* row:{&shifted.n,&shifted.p}) for (auto& d:*row) d.x+=2;
            shifted.width+=2;
            orders.push_back(std::move(shifted));
        }
        std::stable_sort(orders.begin(),orders.end(),[](const auto& a,const auto& b){return n7::width(a)<n7::width(b);});
        std::set<std::vector<std::tuple<std::string,int,bool>>> seen;
        for (const auto& order:orders) {
            int w=n7::width(order);
            if (w>ceiling) break;
            // Spend the larger search budget on the narrowest orders first. Also retain a
            // small set of fallback orders at each larger integer site width.
            auto& [inspected,routed]=audit[w];
            if (w>upper && inspected>=8) continue;
            if (w==lower && inspected>=12 && feasible.count(w) && feasible.at(w).size()>=24) continue;
            std::vector<std::tuple<std::string,int,bool>> signature;
            signature.emplace_back("",w,false);
            for (auto* row:{&order.n,&order.p}) for (auto& d:*row)
                signature.emplace_back(d.fet.name,d.x,d.flipped);
            if (!seen.insert(std::move(signature)).second) continue;
            ++inspected;
            if (inspected<=16 && w<=upper) {
                auto patterned=order;patterned.plan_contacts=true;patterned.flexible_contacts=true;
                route_gate_patterns(cell,patterned,config,evaluate,4);
            }
            for (auto candidate:contact_variants(order)) {
                if (w<=upper && w<=13*n7::pitch && !n7::long_od_gaps(candidate)) {
                    auto tree=n7::route_trunks(candidate,build_jobs(cell,candidate,config));
                    if (tree) evaluate(candidate,std::move(*tree));
                }
                for (int track:{-1,2,8,4,6}) {
                    candidate.m2_jumps=track>=0;
                    candidate.jump_track=std::max(0,track);
                    for (bool gate_access:{false,true}) {
                        if (gate_access && std::none_of(cell.devices.begin(),cell.devices.end(),n7::local_short)) break;
                        candidate.gate_strap_access=gate_access;
                        int seed_count=track<0 && w<=upper ? 3 : 1;
                        for (int seed=0;seed<seed_count;++seed) {
                            auto trial=search_routes(cell,candidate,config,true,seed);
                            if (track<0 && std::all_of(trial.begin(),trial.end(),[](const auto& n){return n.connected;})) {
                                std::vector<const NetRoute*> owners;
                                for (auto& net:trial) owners.push_back(&net);
                                auto window=n7::contact_window(owners,n7::last_column(candidate),candidate.md_bridge);
                                auto fixed=candidate;
                                fixed.cmd_sites=std::move(window.sites);
                                evaluate(fixed,search_routes(cell,fixed,config,true,seed));
                            }
                            evaluate(candidate,std::move(trial));
                            // The two sides of a 57 nm opening are coupled.
                            // Assign their legal phase before choosing taps; leave
                            // the rest of the CMD contour to the dynamic program.
                            int c=candidate.md_bridge;
                            if (track<0 && seed==0 && c>=2 && c<n7::last_column(candidate)) {
                                for (int side:{1,2}) {
                                    auto fixed=candidate;
                                    fixed.cmd_sites.assign(n7::last_column(candidate)/2+1,-1);
                                    fixed.cmd_sites[c/2-1]=side;fixed.cmd_sites[c/2]=3;
                                    fixed.cmd_sites[c/2+1]=3-side;
                                    evaluate(fixed,search_routes(cell,fixed,config,true,seed));
                                }
                            }
                        }
                    }
                }
            }
            if (feasible.count(w)) routed=feasible.at(w).size();
            if (!feasible.empty()) upper=feasible.begin()->first;
        }
    }
    for (auto [w,count]:audit) std::cout<<"H240 width search: "<<w/2<<" nm, "<<count.first<<" orders, "<<count.second<<" viable choices\n";
    std::cout<<"H240 diffusion width lower bound: "<<lower/2<<" nm\n";
}

std::vector<n7::ChannelNet> n7::channel_contacts(const Cell& cell,const Placement& order,const Config& config) {
    std::vector<ChannelNet> nets;
    for (const auto& job:build_jobs(cell,order,config,false)) {
        ChannelNet net{job.name,job.external,{}};
        for (const auto& group:job.contacts) {
            net.contacts.emplace_back();
            for (auto pt:group) net.contacts.back().emplace_back(pt.col,pt.track);
        }
        nets.push_back(std::move(net));
    }
    return nets;
}

// Try the transistor-limited footprint first. A mirror changes pin access and
// the route order even when the two device stripes have symmetric margins.
std::vector<NetRoute> route_h240(const Cell& cell, Placement& layout, const Config& config, std::vector<H240Candidate>* alternatives, bool probe_minimum) {
    // Keep the SMT device order and shared diffusion. Separate adjacent islands
    // sufficiently for two edge gates and a 49 nm OD gap on the H240 grid.
    std::map<int,unsigned> bands;
    for (const auto& d : layout.n) bands[d.x] |= 1;
    for (const auto& d : layout.p) bands[d.x] |= 2;
    std::map<int,int> sites;
    int x=0;
    for (auto it=bands.begin(); it!=bands.end(); ++it) {
        if (it!=bands.begin()) {
            auto prev=std::prev(it);
            x += it->first-prev->first==2 && it->second==prev->second ? 2 : 6;
        }
        sites[it->first]=x;
    }
    for (auto* devices : {&layout.n,&layout.p})
        for (auto& d : *devices) d.x=sites.at(d.x);
    layout.width=x+2;
    if (layout.reported_width>=0) layout.reported_width=layout.width+1;
    bool separated=layout.width!=2*int(layout.n.size()) || layout.width!=2*int(layout.p.size());
    const Placement primary = layout;
    Placement mirror = primary;
    for (auto* devices : {&mirror.n,&mirror.p}) {
        for (auto& device : *devices) {
            device.x = primary.width-device.x-2;
            device.flipped = !device.flipped;
        }
    }
    std::vector<NetRoute> routes;
    std::pair<int,int> best{std::numeric_limits<int>::max(),0};
    n7::AccessScore access{};
    // Width is the outer key. The access score only compares feasible routes
    // at the same physical width. Keep wider witnesses for signoff fallback.
    WidthChoices feasible;
    int evaluated_jumpers=0;
    auto finished=[&]() {
        if (best.first || best.second) return false;
        return !layout.m2_jumps || (access[0]==0 && access[1]<=1 && access[2]==0) || evaluated_jumpers>=96;
    };
    std::map<std::vector<int>,n7::GateAssignment> gate_checks;
    // Keep rare compact metal trees even when their first via-family
    // assignment fails. Rank them by crossovers and actual VIA0 landings.
    auto metal_cost=[](const std::vector<NetRoute>& nets) {
        std::set<std::pair<int,int>> vias;
        for (const auto& net:nets) for (const auto& [a,b]:net.edges)
            for (const auto& pt:{a,b}) if (pt.z==2) vias.emplace(pt.col,pt.y);
        return std::make_pair(int(n7::TopMetal(nets).bars.size()),int(vias.size()));
    };
    std::map<int,std::multimap<std::pair<int,int>,H240Candidate>> family_fallbacks;
    auto assign_contacts=[&](Placement& p,const std::vector<NetRoute>& nets) {
        n7::GateContext context(p,config.library_neighbors);
        auto taps=n7::routed_gates(nets);
        std::vector<int> key{context.w};
        for (auto rail:context.rails) key.push_back(rail.cy==34 ? -rail.cx : rail.cx);
        key.push_back(0);
        for (auto [c,t]:taps) key.push_back(10*c+t);
        key.push_back(-1);
        std::vector<n7::GateVia> diffusion;
        for (const auto& net:nets) for (auto pt:net.terminals) if (!(pt.col%2)) {
            key.push_back(10*pt.col+pt.y/18);
            diffusion.push_back({n7::x(pt.col),n7::y(pt.y/18),16,16});
        }
        auto [it,fresh]=gate_checks.try_emplace(std::move(key));
        if (fresh) it->second=n7::assign_gates(context,taps,std::move(diffusion),probe_minimum);
        if (fresh && !it->second.valid && (feasible.empty() || context.w<=feasible.begin()->first)
            && n7::contacts_clear(p,nets)) {
            auto& pool=family_fallbacks[context.w];
            auto cost=metal_cost(nets);
            if (pool.size()<64 || cost<pool.rbegin()->first) {
                pool.emplace(cost,H240Candidate{p,nets,cost.first});
                if (pool.size()>64) pool.erase(std::prev(pool.end()));
            }
        }
        p.gate_vd_columns=it->second.vd;
        return it->second.valid;
    };
    const bool has_rail_caps=std::any_of(cell.devices.begin(),cell.devices.end(),n7::rail_capacitor);
    auto evaluate = [&](Placement candidate, std::vector<NetRoute> trial) {
        if (has_rail_caps && !n7::supply_gates_connected(candidate)) return false;
        std::vector<const NetRoute*> connected;
        for (const auto& net : trial) if (net.connected) connected.push_back(&net);
        std::pair<int,int> quality{
            static_cast<int>(trial.size()-connected.size()),
            (candidate.plan_contacts ? n7::contact_window(connected,n7::last_column(candidate),candidate.md_bridge).conflicts : 0)+
            n7::long_od_gaps(candidate)+n7::plan_cuts(connected,n7::width(candidate),candidate.flexible_contacts).violations};
        if (candidate.m2_jumps && quality==std::make_pair(0,0)) {
            const auto metal=n7::TopMetal(trial);
            quality.second+=std::count_if(metal.bars.begin(),metal.bars.end(),[&](const auto& bar) {
                return !n7::mirror_safe(bar,n7::width(candidate));
            });
        }
        if (quality==std::make_pair(0,0) && !assign_contacts(candidate,trial)) ++quality.second;
        n7::AccessScore score{};
        if (candidate.m2_jumps && quality==std::make_pair(0,0)) {
            score=n7::escape_score(trial,n7::width(candidate));
            ++evaluated_jumpers;
        }
        if (quality==std::make_pair(0,0)) {
            auto pin_score=score[1] ? score : n7::m1_pin_score(trial,candidate.m2_jumps);
            remember_route(feasible,candidate,trial,pin_score);
        }
        if (quality < best || (quality==best && score<access)) {
            access=score;
            best = quality;
            layout = candidate;
            routes = std::move(trial);
        }
        return finished();
    };
    auto try_layout = [&](const Placement& candidate,bool probe=false) {
        auto trial=search_routes(cell,candidate,config,probe);
        if (!candidate.plan_contacts) return evaluate(candidate,std::move(trial));
        std::vector<const NetRoute*> active;
        for (const auto& net:trial) if (net.connected) active.push_back(&net);
        auto window=n7::contact_window(active,n7::last_column(candidate),candidate.md_bridge);
        if (evaluate(candidate,std::move(trial))) return true;
        auto fixed=candidate;
        fixed.cmd_sites=std::move(window.sites);
        return evaluate(fixed,search_routes(cell,fixed,config,true));
    };
    const int lower_bound=n7::diffusion_lower_bound(cell);
    if (probe_minimum) {
        if (n7::width(primary)!=lower_bound) return {};
        auto probe_buses=[&](Placement order) {
            order.flexible_contacts=true;
            n7::route_buses(order,build_jobs(cell,order,config,false),evaluate);
        };
        probe_buses(primary);
        probe_buses(mirror);
        // A row of parallel fingers can have a second diffusion phase with
        // identical gate order. Try it only when all shared boundaries match.
        if (feasible.empty()) {
            for (bool top:{false,true}) {
                auto order=primary;
                auto& row=top ? order.p : order.n;
                for (auto& d:row) d.flipped=!d.flipped;
                bool shared=true;
                for (size_t i=1;i<row.size();++i) {
                    const auto& a=row[i-1];const auto& b=row[i];
                    if ((a.flipped ? a.fet.drain : a.fet.source)!=(b.flipped ? b.fet.source : b.fet.drain)) shared=false;
                }
                if (shared) probe_buses(order);
            }
        }
    }
    if (!probe_minimum || feasible.empty()) {
        for (auto start:{primary,mirror}) {
            start.plan_contacts=true;start.flexible_contacts=true;
            route_gate_patterns(cell,start,config,evaluate,16);
        }
    }
    if (probe_minimum && feasible.empty()) {
        try_layout(primary,true);
        try_layout(mirror,true);
        if (feasible.empty()) return {};
    }
    if (!probe_minimum && !try_layout(primary,separated) && !try_layout(mirror,separated)) {
        std::set<std::string> active;
        for (const auto& net : routes) active.insert(net.name);
        const Placement* orientations[] = {&primary,&mirror};
        for (const auto* order : orientations) {
            if (!best.first && !best.second) break;
            auto candidate = *order;
            const auto lower = row_columns(order->n,0,true), upper = row_columns(order->p,0,true);
            for (int col=0;col<=order->width && (best.first || best.second);col+=2) {
                for (int track : {4,6}) {
                    const auto& stripe = track==4 ? lower : upper;
                    auto contact = stripe.find(col);
                    if (contact==stripe.end() || !active.count(contact->second.first)) continue;
                    candidate.inner_access_col = col;
                    candidate.inner_access_track = track;
                    if (try_layout(candidate,separated)) break;
                }
            }
        }
        // Retain the old even-site routing capacity for odd-site cells when
        // neither orientation nor a local MD extension resolved congestion.
        if ((best.first || best.second) && (n7::width(primary)/n7::pitch)%2) {
            auto padded = primary;
            padded.extra_routing_site = true;
            if (!try_layout(padded,separated)) {
                mirror.extra_routing_site = true;
                try_layout(mirror,separated);
            }
        }
    }
    if (!probe_minimum && (separated || std::any_of(cell.devices.begin(),cell.devices.end(),n7::local_short)) && (best.first || best.second)) {
        auto orders=n7::island_orders(cell);
        orders.insert(orders.begin(),layout);
        orders.insert(orders.begin(),primary);
        auto clean=finished;
        auto probe_contacts = [&](Placement order) {
            if (try_layout(order,true)) return;
            for (int track : {4,6}) {
                const auto stripe=row_columns(track==4 ? order.n : order.p,0,true);
                for (const auto& [col,contact]:stripe) {
                    if (col%2 || contact.first=="VDD" || contact.first=="VSS") continue;
                    auto candidate=order;
                    candidate.inner_access_col=col;
                    candidate.inner_access_track=track;
                    if (try_layout(candidate,true)) return;
                }
            }
        };
        auto search_contacts = [&]() {
            auto contact_orders=n7::island_orders(cell,true);
            contact_orders.insert(contact_orders.begin(),orders.begin(),orders.end());
            for (auto order:contact_orders) {
                if (clean()) break;
                order.inner_access_col=-1;
                order.flexible_contacts=true;
                order.plan_contacts=true;
                for (int guards=0;guards<=1 && !clean();++guards) {
                    if (guards) {
                        for (auto* row:{&order.n,&order.p}) for (auto& d:*row) d.x+=2;
                        order.width+=2;
                        order.extra_routing_site=true;
                    }
                    order.md_bridge=-1;
                    if (try_layout(order,true)) break;
                    const auto n=row_columns(order.n,0,true),p=row_columns(order.p,0,true);
                    for (const auto& [col,sd]:n) {
                        if (col%2 || !p.count(col) || p.at(col).first!=sd.first ||
                            sd.first=="VSS" || sd.first=="VDD") continue;
                        order.md_bridge=col;
                        if (try_layout(order,true)) break;
                    }
                }
            }
            if (clean()) return;
            for (auto order:contact_orders) {
                if (clean()) break;
                order.m2_jumps=true;order.plan_contacts=true;order.flexible_contacts=true;
                order.inner_access_col=-1;
                for (auto* row:{&order.n,&order.p}) for (auto& d:*row) d.x+=2;
                order.width+=2;order.extra_routing_site=true;
                if (n7::long_od_gaps(order)) continue;
                for (int track:{2,8,4,6}) {
                    order.jump_track=track;
                    if (try_layout(order,true)) break;
                }
            }
        };
        for (bool jumps : {false,true}) {
            if (clean()) break;
            if (jumps) {
                search_contacts();
                if (clean()) break;
            }
            for (auto order : orders) {
                order.m2_jumps=jumps;
                order.flexible_contacts=true;
                if (try_layout(order,true)) break;
                // Guard sites add clearance to fixed boundary cuts.
                for (auto* row : {&order.n,&order.p})
                    for (auto& device : *row) device.x+=2;
                order.width+=2;
                order.extra_routing_site=true;
                probe_contacts(order);
                if (clean()) break;
                // Split one shared diffusion when its extra PODE columns free
                // an M1 track or space the required M0 cuts farther apart.
                std::set<int> seams;
                for (const auto& d:order.n) seams.insert(d.x);
                for (auto seam:seams) {
                    if (seam==*seams.begin()) continue;
                    auto expanded=order;
                    for (auto* row : {&expanded.n,&expanded.p})
                        for (auto& device : *row) if (device.x>=seam) device.x+=4;
                    expanded.width+=4;
                    if (try_layout(expanded,true)) break;
                }
                if (clean()) break;
            }
            if (clean()) break;
        }
    }
    if (!probe_minimum) search_widths(cell,config,n7::width(layout),feasible,evaluate);
    else std::cout<<"H240 diffusion width lower bound: "<<lower_bound/2<<" nm\n";
    for (auto& [w,patterns]:family_fallbacks) {
        if (!feasible.empty() && w>feasible.begin()->first) break;
        bool already_routed=feasible.count(w);
        auto target=already_routed ? metal_cost(feasible.at(w).begin()->second.routes)
                                   : std::make_pair(std::numeric_limits<int>::max(),std::numeric_limits<int>::max());
        for (auto& [cost,option]:patterns) {
            if (already_routed && cost>=target) break;
            auto& p=option.placement;
            const auto& nets=option.routes;
            n7::GateSites md;
            for (const auto& net:nets) for (const auto& pt:net.terminals)
                if (!(pt.col%2)) md.emplace_back(pt.col,pt.y/18);
            std::sort(md.begin(),md.end());
            md.erase(std::unique(md.begin(),md.end()),md.end());
            if (!n7::try_md_family(n7::GateContext(p,config.library_neighbors),n7::routed_gates(nets),md,p)) continue;
            auto score=n7::escape_score(nets,w);
            if (!score[1]) score=n7::m1_pin_score(nets,p.m2_jumps);
            remember_route(feasible,p,nets,score);
        }
    }
    if (!feasible.empty()) {
        for (auto& [w,choices]:feasible) {
            std::cout<<"H240 viable width: "<<w/2<<" nm, "<<choices.size()<<" ranked choices\n";
            for (auto& [score,candidate]:choices) {
                if (score[1]==1) candidate.placement.metal_style=H240MetalStyle::TrackAligned;
                if (alternatives) alternatives->push_back(candidate);
            }
        }
        const auto& first=*feasible.begin()->second.begin();
        layout=first.second.placement;routes=first.second.routes;access=first.first;
    } else throw std::runtime_error("H240 search found no connected placement with legal cuts");
    if (layout.m2_jumps && n7::TopMetal(routes).bars.size()==1)
        layout.metal_style=H240MetalStyle::TrackAligned;
    if (layout.m2_jumps) std::cout<<"H240 M2 access probe: "<<access[0]<<" inaccessible pin orientations, "
        <<access[2]<<" with one entry; "<<evaluated_jumpers<<" fully routed candidates evaluated\n";
    std::cout << "H240 footprint: " << n7::width(layout)/2 << " nm, contact and cut prechecks passed" << '\n';
    if (layout.inner_access_col>=0)
        std::cout << "H240 inner diffusion contact: column " << layout.inner_access_col
                  << ", track " << layout.inner_access_track << '\n';
    return routes;
}
} // namespace stdgen
