#include "routing/detail.hpp"
#include "tech/tsmc7/grid.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include <algorithm>
#include <iostream>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <unordered_map>

namespace stdgen::routing_detail {

Row row_columns(const std::vector<Placed>& devices) {
    Row columns;
    for (const auto& p : devices) {
        const auto& f = p.fet;
        auto put = [&](int col, const std::string& net) {
            auto [it, added] = columns.emplace(col, net);
            if (!added && it->second != net)
                throw std::runtime_error("diffusion short at column " + std::to_string(col));
        };
        put(p.x, p.flipped ? f.source : f.drain);
        put(p.x + 1, f.gate);
        put(p.x + 2, p.flipped ? f.drain : f.source);
    }
    return columns;
}

// The complete graph includes a virtual port at the integer mean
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
    // Preserve edge tie ordering for seeded routing.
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

std::vector<Job> build_jobs(const Cell& cell, const Placement& p, bool build_tree) {
    std::vector<Job> jobs;
    std::unordered_map<std::string, std::vector<Access>> by_net;
    auto lower = row_columns(p.n);
    auto upper = row_columns(p.p);
    // Keep net IDs stable for a fixed placement and routing seed.
    for (int col=0;col<=p.width;++col) for (const Row* band:{&lower,&upper}) {
        const auto it=band->find(col);
        if (it==band->end() || by_net.count(it->second)) continue;
        if (by_net.size()+1>=by_net.bucket_count()) by_net.rehash(by_net.bucket_count()*2);
        by_net.try_emplace(it->second);
    }
    std::set<int> straps[2];
    for (int top:{0,1}) {
        n7::RailGateRuns rail(top ? p.p : p.n);
        straps[top]=std::move(rail.straps);
        for (const auto& run:rail.runs) {
            Job supply{top ? "VDD" : "VSS",{},{},{}};
            const auto& opposite=top ? lower : upper;
            bool continuous=std::all_of(run.begin(),run.end(),[&](int c) {
                auto other=opposite.find(c);
                return other==opposite.end() || other->second==supply.name;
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
        for (int gate:straps[0]) if (straps[1].count(gate) && lower.at(gate)==upper.at(gate))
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
    // Add all diffusion groups before gate groups.
    for (int parity : {0,1}) for (int col=parity; col<=p.width; col+=2) {
        auto lo = lower.find(col), hi = upper.find(col);
        if (col % 2 && (lo != lower.end() || hi != upper.end())) {
            if (lo!=lower.end() && hi!=upper.end() && lo->second != hi->second) {
                for (int top=0;top<=1;++top) if (!straps[top].count(col)) {
                    int track=top ? 6 : 4;
                    auto [first,last]=n7::inner_columns(p);
                    bool blocked=p.inner_access_col>=0 && p.inner_access_track==track
                                 && col>=first-1 && col<=last+1;
                    by_net[(top ? hi : lo)->second].push_back(blocked ? Access{} : Access{{col,track,1}});
                }
                continue;
            }
            bool strapped=straps[0].count(col) || straps[1].count(col);
            if (strapped && !p.gate_strap_access) continue;
            Access sites;
            for (int t:{2,3}) {
                if (!p.cmd_sites.empty() &&
                    ((std::max(0,p.cmd_sites[col/2])|std::max(0,p.cmd_sites[col/2+1])) & (t==2 ? 1 : 2))) continue;
                if (p.inner_access_col>=0 && 2*t==p.inner_access_track) {
                    auto [first,last]=n7::inner_columns(p);
                    if (col>=first-1 && col<=last+1) continue;
                } // MP must clear the extended MD.
                sites.push_back({col,2*t,1});
            }
            const auto& gate = lo!=lower.end() ? lo->second : hi->second;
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
            const auto& net = it->second;
            Access access;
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
            by_net[net].push_back(std::move(access));
        }
    }
    for (auto& [id,sites]:local) by_net[local_name.at(id)].push_back(std::move(sites));
    for (auto& [name, contacts] : by_net) {
        if (name=="VDD" || name=="VSS") continue;
        bool external = std::find(cell.pins.begin(),cell.pins.end(),name) != cell.pins.end();
        if (external || contacts.size()>1) {
            jobs.push_back({name,std::move(contacts),external,{}});
            if (build_tree && std::none_of(jobs.back().contacts.begin(),jobs.back().contacts.end(),
                             [](const Access& sites){return sites.empty();})) make_spanning_tree(jobs.back());
        }
    }
    for (const auto& pin: cell.pins)
        if (pin!="VDD" && pin!="VSS" && pin!="VPP" && pin!="VBB" && !by_net.count(pin))
            std::cerr<<pin<<": port has no transistor access and is omitted from routing\n";
    return jobs;
}

Tracks::Tracks(int columns,int rows,int cap) : last(columns),top(rows>1 ? 12*rows-2 : 8),
    physical_rows(rows>1 ? rows:0),levels(physical_rows ? 2*cap+2 : 6),
    halos(std::make_shared<HaloCache>(node_count())),same_net_halos(std::make_shared<HaloCache>(node_count())),
    window_halos(std::make_shared<HaloCache>((last+1)*size_t(top+1))),
    occupied((node_count()+63)/64),blocked(occupied.size()),devices(occupied.size()) {}

std::size_t Tracks::node_count() const {return (static_cast<std::size_t>(last)+1)*(top+1)*levels;}

std::size_t Tracks::index(Node n) const {
    return (static_cast<std::size_t>(n.track)*(last+1)+n.col)*levels+n.z;
}

void Tracks::mark(Bits& bits,std::size_t i) {bits[i/64]|=std::uint64_t(1)<<(i%64);}

bool Tracks::has(const Bits& bits,std::size_t i) {return (bits[i/64]>>(i%64))&1;}

void Tracks::reserve(const Bits& used,const Bits& keepout) {
    for (std::size_t i=0;i<used.size();++i) {
        occupied[i]|=used[i]; blocked[i]|=keepout[i];
    }
}

bool Tracks::geometry_conflict(Node a,Node b,n7::NetRelation relation) const {
    int w=n7::x(last)+n7::pitch,h=physical_rows*n7::height;
    auto box=[&](Node n,int z){return n7::footprint(n.col,n.track,z,w,h);};
    auto ca=box(a,a.z),cb=box(b,b.z);
    if (a.z==0 && b.z==0 && cpo_pairs &&
        cpo_pairs->count(std::minmax(int(index(a)),int(index(b))))) return true;
    if (a.z==2) {
        auto ma=box(a,3),mb=box(b,3);
        if (!variable_via0) return n7::track_conflict(ca,cb,relation,&ma,&mb);
        for (int da:n7::via0_shifts) for (int db:n7::via0_shifts) {
            auto va=ca,vb=cb;va.left+=da;va.right+=da;vb.left+=db;vb.right+=db;
            if (!n7::track_conflict(va,vb,relation,&ma,&mb)) return false;
        }
        return true;
    }
    return n7::track_conflict(ca,cb,relation);
}

const std::vector<size_t>& Tracks::halo(Node n,n7::NetRelation relation) const {
    auto& cache=relation==n7::NetRelation::Same ? *same_net_halos : *halos;
    auto& slot=cache.at(index(n));
    std::call_once(slot.ready,[&] {
        std::vector<size_t> sites;
        // Conservative center separations in half nm, before snapping.
        // Include both pad extents and inward slides at opposite cell edges.
        // PO-domain conflicts outside these spacing bounds are added below.
        int dc=20,dt=36;
        switch (n.z) {
        case 0: dc=2; dt=3; break;   // 32 + 74
        case 1: dc=1; dt=0; break;   // M0, adjacent columns on this track
        case 2: dc=3; dt=4; break;   // 40 + 100 + two VIA0 offsets of 5
        case 3: dc=2; dt=14; break;  // M1, 74 + 40 by 200 + 240 + 2*60
        case 4: dc=4; dt=6; break;   // VIA1, 40 + 188
        case 5: dc=13; dt=20; break; // M2, 368 + 232 + 2*70 by 40 + 758
        }
        for (int c=std::max(0,n.col-dc);c<=std::min(last,n.col+dc);++c)
            for (int t=std::max(0,n.track-dt);t<=std::min(top,n.track+dt);++t)
                if (geometry_conflict(n,{c,t,n.z},relation)) sites.push_back(index({c,t,n.z}));
        if (n.z==0 && cpo_pairs) {
            // A PO domain can extend beyond the local spacing halo.
            int id=index(n);
            for (auto [a,b]:*cpo_pairs) {
                int other=a==id ? b : b==id ? a : -1;
                if (other<0) continue;
                const int xy=other/levels;
                if (std::abs(xy/(last+1)-n.track)>dt || std::abs(xy%(last+1)-n.col)>dc)
                    sites.push_back(other);
            }
        }
        slot.sites=std::move(sites);
    });
    return slot.sites;
}

void Tracks::mark_keepout(Bits& bits,Node n,n7::NetRelation relation) const {
    mark(bits,index(n));
    if (physical_rows) {
        for (auto i:halo(n,relation)) mark(bits,i);
        return;
    }
    if (n.z==0) return;
    if (n.z==5) {
        for (int c=0;c<=last;++c) mark(bits,index({c,n.track,5}));
        return;
    }
    if (n.z==3) {
        // The writer forms one continuous vertical conductor per M1 column.
        for (int t=2;t<=top;++t) mark(bits,index({n.col,t,3}));
        return;
    }
    if (n.col>0) mark(bits,index({n.col-1,n.track,n.z}));
    if (n.col<last) mark(bits,index({n.col+1,n.track,n.z}));
    if (n.track>0) mark(bits,index({n.col,n.track-1,n.z}));
    if (n.track<top) mark(bits,index({n.col,n.track+1,n.z}));
}

Point Tracks::physical(Node n) const {
    const long long x=static_cast<long long>(n.col)*(n7::pitch/4);
    if (x>std::numeric_limits<int>::max() || x<std::numeric_limits<int>::min())
        throw std::overflow_error("route coordinate is outside integer range");
    return {static_cast<int>(x),n.track*18,n.z,n.col};
}

Tracks::Neighbors Tracks::neighbors(Node a) const {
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
        if (a.track>2) out.push_back({a.col,a.track-1,3});
        if (a.track<top) out.push_back({a.col,a.track+1,3});
        if (a.track%2==0 && a.track%12 != 0) {
            out.push_back({a.col,a.track,1});
            if (m2_jumps && (!jump_track || jump_track==a.track)) out.push_back({a.col,a.track,5});
        }
    }
    return out;
}

// Price both the M0 landing and the first available even-column M1 exits.
// Several equivalent landings can lead to the same vertical stripe.
void price_access_group(const Tracks& grid,const Access& group,std::vector<int>& costs) {
    auto open=[&](Node n){return !Tracks::has(grid.blocked,grid.index(n));};
    const int free=std::count_if(group.begin(),group.end(),[&](Node n){return open({n.col,n.track,1});});
    if (!free) return;
    const int penalty=free==1 ? 4096:128/free+1;
    std::set<Node> exits;
    for (Node n:group) {
        Node pad{n.col,n.track,1};
        if (!open(pad)) continue;
        for (auto k:grid.halo(pad,n7::NetRelation::Different))
            costs[k]=std::min(16384,costs[k]+penalty);
        for (int col=n.col-n.col%2;col<=n.col+n.col%2;col+=2) {
            Node m1{col,n.track,3};
            if (open({col,n.track,1}) && open({col,n.track,2}) && open(m1)) exits.insert(m1);
        }
    }
    if (!exits.empty()) {
        const int price=24/static_cast<int>(exits.size());
        for (Node m1:exits)
            for (auto k:grid.halo(m1,n7::NetRelation::Different)) costs[k]+=price;
    }
}

void add_corridor_prices(const Tracks::Bits& keepout,std::vector<int>& prices) {
    // Count each incumbent tree once at each site in its spacing halo.
    for (size_t word=0;word<keepout.size();++word)
        for (auto bits=keepout[word];bits;bits&=bits-1)
            prices[64*word+__builtin_ctzll(bits)]+=24;
}

int level(Node n) {return (n.z+1)/2;}
int distance(Node a,Node b) {
    return std::abs(a.col-b.col)+3*std::abs(a.track-b.track)+5*std::abs(level(a)-level(b));
}

} // namespace stdgen::routing_detail
