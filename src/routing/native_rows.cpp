#include "search_log.hpp"
#include "routing/detail.hpp"
#include "tech/tsmc7/block_contacts.hpp"
#include "tech/tsmc7/native_contacts.hpp"
#include "tech/tsmc7/sat_router.hpp"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <numeric>

namespace stdgen::routing_detail {

// Build all terminal sets before any signal is routed. Include a local
// singleton when that net recurs elsewhere, even if it is not a cell pin.
n7::SatGrid sat_grid(Tracks& grid,const std::vector<Job>& jobs,const Placement& p) {
    n7::SatGrid out{};
    out.rows=grid.physical_rows;out.width=n7::width(p);out.last_column=grid.last;out.plan_contacts=p.plan_contacts;
    for (int r=0;r<out.rows;++r) out.contact_rows.emplace_back(n7::row_view(p,r));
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

} // namespace stdgen::routing_detail

namespace stdgen {
using namespace routing_detail;

namespace {
enum class GateContacts { None, Mandatory, All };

std::vector<n7::DiffusionGroup> local_contacts(const Cell& cell,const Placement& block,GateContacts gates) {
    auto row=block;
    row.plan_contacts=row.gate_strap_access=true;
    std::set<std::string> members,present,external(cell.pins.begin(),cell.pins.end());
    for (auto band:{&row.n,&row.p}) for (const auto& d:*band) {
        members.insert(d.fet.name);
        present.insert({d.fet.gate,d.fet.source,d.fet.drain});
    }
    std::set<std::string> cross_block_gates;
    for (const auto& d:cell.devices) if (!members.count(d.name)) {
        external.insert({d.gate,d.source,d.drain});
        if (gates==GateContacts::Mandatory) cross_block_gates.insert(d.gate);
    }
    Cell local{cell.name,{},{}};
    std::set_intersection(present.begin(),present.end(),external.begin(),external.end(),
                          std::back_inserter(local.pins));
    std::vector<n7::DiffusionGroup> out;
    for (const auto& job:build_jobs(local,row,false)) {
        if (n7::rail(job.name)) continue;
        for (const auto& group:job.contacts) {
            if ((gates==GateContacts::None || cross_block_gates.count(job.name)) &&
                std::any_of(group.begin(),group.end(),[](Node n){return n.col%2;})) continue;
            n7::DiffusionGroup g{job.name,{}};
            for (auto n:group) g.sites.emplace_back(n.col,n.track);
            out.push_back(std::move(g));
        }
    }
    return out;
}
}

std::vector<n7::DiffusionGroup> n7::block_diffusions(const Cell& cell,const Placement& block) {
    return local_contacts(cell,block,GateContacts::None);
}

std::vector<n7::DiffusionGroup> n7::block_contacts(const Cell& cell,const Placement& block,
                                                    bool include_cross_block_gates) {
    return local_contacts(cell,block,include_cross_block_gates ? GateContacts::All : GateContacts::Mandatory);
}

struct n7::RowRouteInputs {
    int rows=0,width=0;
    size_t md_bridges=0;
    RowGeometry devices;
    std::vector<Job> jobs;
    std::vector<CpoEndpoint> endpoints;
};

// contacts_clear permits one MP per PO column per printed row.
// Relax holes in each row domain and match intervals by earliest deadline.
// Even this relaxation failing certifies that the contact mode is impossible.
// Do not prune partial tiles: a new seam can extend a terminal into another row.
std::optional<int> routing_detail::gate_landing_failure(const std::vector<Job>& jobs,int rows,
                                                       std::string& evidence) {
    using Interval=std::pair<int,int>; // last, first
    std::map<int,std::vector<Interval>> columns;
    std::set<std::pair<std::string,int>> considered;
    for (const auto& job:jobs) {
        for (const auto& group:job.contacts) {
            if (group.empty()) continue;
            int col=group.front().col;
            if (!(col%2) || !std::all_of(group.begin(),group.end(),[&](Node n){return n.col==col;}))
                continue;
            // Use one demand per net and column. Coincident terminals
            // within a net could share the same printed contact.
            if (!considered.emplace(job.name,col).second) continue;
            int first=rows,last=-1;
            for (auto n:group) {
                first=std::min(first,n.track/12);
                last=std::max(last,n.track/12);
            }
            if (first>=0 && last<rows) columns[col].emplace_back(last,first);
        }
    }
    for (auto& [col,intervals]:columns) {
        if (intervals.size()<2) continue;
        std::sort(intervals.begin(),intervals.end());
        std::vector<bool> used(rows);
        for (auto [last,first]:intervals) {
            int row=first;
            while (row<=last && used[row]) ++row;
            if (row>last) {
                evidence="MP column="+std::to_string(col)+" last_row="+std::to_string(last);
                return last;
            }
            used[row]=true;
        }
    }
    return {};
}

std::optional<int> n7::gate_landing_failure(const RowRouteInputs& input,std::string& evidence) {
    return routing_detail::gate_landing_failure(input.jobs,input.rows,evidence);
}

// Count remaining branches after FEOL sharing, with a scarcity surcharge
// for each required group. Twelve gives exact weights for 1-4 access sites.
std::optional<int> n7::compulsory_cut_failure(const RowRouteInputs& prepared,std::string& evidence) {
    std::vector<CutSite> witness;
    auto row=compulsory_cut_conflict(prepared.jobs,prepared.rows,prepared.width,witness);
    if (row) {
        std::ostringstream sites;
        for (auto site:witness) sites<<" (track="<<site.track<<",col="<<site.col<<",owner="<<site.owner<<")";
        evidence=sites.str();
    }
    return row;
}

int n7::contact_demand(const RowRouteInputs& prepared) {
    int demand=0;
    for (const auto& job:prepared.jobs) {
        demand+=12*(int(job.contacts.size())-1+job.external);
        for (const auto& group:job.contacts) demand+=12/std::max(1,int(group.size()));
    }
    return demand;
}

// A tree edge can take either L-shaped path. Price both at half
// demand, or their common projection at full demand. Branches of a
// single net share a corridor. This estimate never rejects a layout.
long long routing_detail::channel_pressure(const std::vector<Job>& jobs) {
    using Channel=std::tuple<bool,int,int>; // vertical, row, column
    std::map<Channel,int> load;
    for (const auto& job:jobs) {
        std::vector<std::pair<int,int>> centers;
        for (const auto& group:job.contacts) {
            long long x=0,y=0;
            for (auto n:group) {x+=n.col;y+=n.track;}
            if (group.empty()) throw std::logic_error("empty terminal in prepared routing tree");
            centers.emplace_back(x/group.size(),y/group.size()/12);
        }
        if (job.external) centers.emplace_back(job.virtual_site.col,job.virtual_site.track/12);
        std::map<Channel,int> usage;
        auto reserve=[&](Channel key,bool shared) {
            auto& demand=usage[key];
            demand=std::max(demand,shared ? 2:1);
        };
        for (auto [i,j]:job.spanning_tree) {
            auto [a,r]=centers.at(i);
            auto [b,t]=centers.at(j);
            for (int x=std::min(a,b);x<std::max(a,b);++x)
                for (int row:{r,t}) reserve({false,row,x},r==t);
            // M1 axes are one CPP apart on the half-pitch grid.
            for (int row=std::min(r,t);row<std::max(r,t);++row)
                for (int x:{a,b}) reserve({true,row,x/2},a/2==b/2);
        }
        for (auto& [key,demand]:usage) load[key]+=demand;
    }
    long long score=0;
    for (auto& [key,demand]:load) {
        const bool vertical=std::get<0>(key);
        // Four M0 tracks per row and one M1 track per axis, in half units.
        const int overflow=std::max(0,demand-(vertical ? 2:8));
        score+=demand*(vertical ? 5:1)+8LL*overflow*overflow;
    }
    return score;
}

// A group can use any of its contacts. A cut is unavoidable only if one
// whole group lies on each side. Charge the overlap of all such net spans
// quadratically, using grid coordinates, before committing to any landing.
long long n7::routing_pressure(const RowRouteInputs& in) {
    std::map<int,int> vertical,horizontal;
    long long cost=0;
    for (const auto& job:in.jobs) {
        int left=std::numeric_limits<int>::max(),right=-1,bottom=left,top=-1;
        for (const auto& group:job.contacts) {
            int x0=std::numeric_limits<int>::max(),x1=-1,y0=x0,y1=-1;
            if (group.empty()) continue;
            for (auto pt:group) {
                x0=std::min(x0,pt.col);x1=std::max(x1,pt.col);
                y0=std::min(y0,pt.track);y1=std::max(y1,pt.track);
            }
            left=std::min(left,x1);right=std::max(right,x0);
            bottom=std::min(bottom,y1);top=std::max(top,y0);
        }
        if (right>left) {
            ++horizontal[left];--horizontal[right];
            cost+=3LL*(right-left);
        }
        if (top>bottom) {
            ++vertical[bottom];--vertical[top];
            cost+=2LL*(top-bottom);
        }
    }
    for (auto* cuts:{&horizontal,&vertical}) {
        int active=0,last=0;
        for (auto [pos,delta]:*cuts) {
            cost+=1LL*active*active*(pos-last)/4;
            active+=delta;last=pos;
        }
    }
    return cost+channel_pressure(in.jobs);
}

bool routing_detail::covers_contacts(const NetRoute& route,const Job& job) {
    if (!route.connected || (route.pin.z>=0)!=job.external) return false;
    std::set<std::pair<int,int>> used;
    for (auto p:route.terminals) used.emplace(p.col,p.y/18);
    auto unmatched=used;
    for (const auto& group:job.contacts) {
        bool hit=false;
        for (auto n:group) if (used.count({n.col,n.track})) {
            hit=true;
            unmatched.erase({n.col,n.track});
        }
        if (!hit) return false;
    }
    return unmatched.empty();
}

// A donor may have used two different contacts on one continuous PO or
// MD as an implicit wire. Moving a device can split that conductor while
// leaving both contact sites available. Rebuild those equivalences on the
// destination and require every drawn branch to reach the same component.
bool routing_detail::connected_on_placement(const NetRoute& route,const Job& job) {
    if (!covers_contacts(route,job) || route.edges.empty()) return false;
    std::map<Node,size_t> nodes;
    std::vector<size_t> parent;
    auto index=[&](Point p){
        auto [it,fresh]=nodes.emplace(Node{p.col,p.y/18,p.z},parent.size());
        if (fresh) parent.push_back(it->second);
        return it->second;
    };
    auto root=[&](size_t i){
        while (parent[i]!=i) {parent[i]=parent[parent[i]];i=parent[i];}
        return i;
    };
    for (const auto& [a,b]:route.edges) {
        auto i=index(a),j=index(b);
        parent[root(i)]=root(j);
    }
    for (const auto& group:job.contacts) {
        std::optional<size_t> first;
        for (auto n:group) {
            auto it=nodes.find({n.col,n.track,0});
            if (it==nodes.end()) continue;
            if (!first) first=it->second;
            else if (!job.metal_gate_tree || !(n.col%2)) parent[root(it->second)]=root(*first);
        }
        if (!first) return false;
    }
    if (job.external && !nodes.count({route.pin.col,route.pin.y/18,route.pin.z})) return false;
    for (size_t i=1;i<parent.size();++i) if (root(i)!=root(0)) return false;
    return true;
}

// A row edit can move several connected islands by different amounts.
// The first landing fixes each possible whole-CPP translation of a tree.
// Recheck every other landing and every implicit PO/MD connection before
// offering the result to destination-grid replay.
bool routing_detail::translate_tree(NetRoute& route,const Job& job,int last) {
    if (!route.connected || route.terminals.empty() || route.name!=job.name ||
        (route.pin.z>=0)!=job.external || covers_contacts(route,job)) return false;
    const auto anchor=route.terminals.front();
    std::set<std::pair<int,int>> offsets;
    for (const auto& group:job.contacts) for (auto n:group) {
        const int dx=n.col-anchor.col;
        if (dx && !(dx%2) && n.track*18==anchor.y) offsets.emplace(std::abs(dx),dx);
    }
    for (const auto& offset:offsets) {
        bool valid=true;
        auto move=[&](Point& pt) {
            pt.col+=offset.second;
            pt.x=pt.col*(n7::pitch/4);
            if (pt.col<0 || pt.col>last) valid=false;
        };
        auto copy=route;
        for (auto& t:copy.terminals) move(t);
        if (!valid || !covers_contacts(copy,job)) continue;
        if (copy.pin.z>=0) move(copy.pin);
        for (auto& [a,b]:copy.edges) {move(a);move(b);}
        for (auto& path:copy.paths) for (auto& t:path) move(t);
        if (!valid || !connected_on_placement(copy,job)) continue;
        route=std::move(copy);
        return true;
    }
    return false;
}

size_t n7::relocate_trees(const RowRouteInputs& prepared,std::vector<NetRoute>& routes) {
    const int last=2*(prepared.width/pitch-2);
    size_t moved=0;
    for (auto& route:routes) {
        auto it=std::find_if(prepared.jobs.begin(),prepared.jobs.end(),
                             [&](const Job& job){return route.name==job.name;});
        if (it!=prepared.jobs.end() && translate_tree(route,*it,last)) ++moved;
    }
    return moved;
}

std::pair<int,int> n7::repair_demand(const RowRouteInputs& prepared,const std::vector<NetRoute>& prior) {
    int changed=0,branches=0;
    for (const auto& job:prepared.jobs) {
        auto old=std::find_if(prior.begin(),prior.end(),[&](const NetRoute& r){return r.name==job.name;});
        if (old!=prior.end() && covers_contacts(*old,job)) continue;
        ++changed;
        int demand=12*(int(job.contacts.size())-1+job.external);
        for (const auto& group:job.contacts) demand+=12/std::max(1,int(group.size()));
        branches+=demand*(old!=prior.end() && !old->connected ? 3 : 1);
    }
    return {branches,changed};
}

const std::vector<Job>& routing_detail::row_jobs(const n7::RowRouteInputs& prepared) {
    return prepared.jobs;
}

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

// Keep the printed PO intact. For a long signal gate require separate metal
// landings, each chosen by the normal router from one band of active rows.
// PODE-only extensions do not count as loads. A group containing alternative
// MD or strap contacts is not a single, independently tappable gate.
static bool gate_tap_groups(std::vector<Access>& groups,Access sites,
                            const std::set<int>& rows,int limit) {
    if (int(rows.size())<=limit || rows.count(-1) ||
        !std::all_of(sites.begin(),sites.end(),[&](Node n){return n.col==sites.front().col;})) {
        groups.push_back(std::move(sites));
        return true;
    }
    auto row=rows.begin();
    while (row!=rows.end()) {
        Access band;
        for (int i=0;i<limit && row!=rows.end();++i,++row)
            for (auto site:sites) if (site.track/12==*row) band.push_back(site);
        if (band.empty()) return false;
        groups.push_back(std::move(band));
    }
    return true;
}

std::shared_ptr<const n7::RowRouteInputs> n7::prepare_row_route(const Cell& cell,const Placement& p,const Config& cfg,bool& cpo_rejected) {
    cpo_rejected=false;
    auto inputs=std::make_shared<RowRouteInputs>();
    inputs->rows=cfg.rows;
    inputs->width=width(p);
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
        for (auto job:build_jobs(local,row,false)) {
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
        const auto row=row_view(p,r);
        draw(local_geometry,row,{});
        if (p.signal_bridge_row==r) {
            std::string failure;
            if (!budget_od(local_geometry,row,failure)) return {};
        }
        append_device_row(devices,local_geometry,r,windows,p.fixed_cpo);
    }
    if (!signal_bridges_ok(devices,p,cfg.rows)) return {};
    if (!md_bridges_ok(devices,p,windows)) return {};
    for (const auto& seam:windows.md) inputs->md_bridges+=seam.size();
    std::set<std::string> tapped;
    for (auto& [name,groups]:all) {
        using Domain=std::tuple<int,int,int>;
        std::map<Domain,size_t> first;
        std::vector<size_t> parents(groups.size());
        std::iota(parents.begin(),parents.end(),0);
        auto root=[&](size_t i){while (parents[i]!=i) i=parents[i];return i;};
        // Capture original device rows before PO access is expanded across seams.
        std::vector<int> source_rows;
        if (cfg.gate_tap_rows && !n7::rail(name.substr(0,name.find('@')))) {
            for (const auto& group:groups) {
                const int col=group.front().col;
                bool gate=col%2 && std::all_of(group.begin(),group.end(),[&](Node n){return n.col==col;});
                source_rows.push_back(gate ? group.front().track/12 : -1);
            }
        }
        for (size_t i=0;i<groups.size();++i) {
            std::set<Domain> domains;
            for (auto n:groups[i]) if (n.col%2) {
                for (auto [lo,hi]:conducting_spans(devices,17,x(n.col)))
                    if (lo<y(n.track) && y(n.track)<hi) domains.emplace(n.col,lo,hi);
            }
            // The outer access belongs to the facing diffusion even when
            // an optional inner landing is currently covered by central CMD.
            for (auto n:groups[i]) if (!(n.col%2)) {
                const int r=n.track/12,local=local_track(n.track);
                const int edge=r+int((local>=6)!=(r%2!=0));
                auto it=windows.md[edge].find(n.col);
                if (it==windows.md[edge].end() || it->second!=name) continue;
                auto [other,fresh]=first.emplace(Domain{n.col,edge,edge},i);
                if (!fresh) parents[root(i)]=root(other->second);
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
        std::map<size_t,std::set<int>> active_rows;
        for (size_t i=0;i<groups.size();++i) {
            auto& g=merged[root(i)];g.insert(g.end(),groups[i].begin(),groups[i].end());
            if (!source_rows.empty()) active_rows[root(i)].insert(source_rows[i]);
        }
        groups.clear();
        for (auto& [id,sites]:merged) {
            std::sort(sites.begin(),sites.end());
            sites.erase(std::unique(sites.begin(),sites.end()),sites.end());
            if (sites.empty()) return {};
            if (source_rows.empty()) groups.push_back(std::move(sites));
            else if (!gate_tap_groups(groups,std::move(sites),active_rows.at(id),cfg.gate_tap_rows)) return {};
        }
        if (groups.size()>merged.size()) tapped.insert(name);
    }
    auto& jobs=inputs->jobs;
    for (auto& [name,groups]:all) if (groups.size()>1 || pins.count(name)) {
        jobs.push_back({name,std::move(groups),bool(pins.count(name)),{}});
        jobs.back().metal_gate_tree=tapped.count(name)!=0;
        make_spanning_tree(jobs.back());
    }
    for (const auto& name:pins)
        if (!n7::rail(name) && name!="VBB" && name!="VPP" && !all.count(name)) return {};
    inputs->endpoints=cpo_endpoints(devices,p);
    for (const auto& end:inputs->endpoints) if (mandatory_double_mp(end,jobs)) {
        cpo_rejected=true;
        search_log("CPO.R.7 mandatory double MP axis_nm=",end.axis/2.0," cut_y_nm=",end.cut_y/2.0);
        return {};
    }
    return inputs;
}
// Revalidate after shortening, repair or SAT, which can replace a whole tree.
bool n7::gate_taps_connected(const Cell& cell,const Placement& p,const Config& cfg,
                             const std::vector<NetRoute>& routes) {
    bool rejected=false;
    auto inputs=prepare_row_route(cell,p,cfg,rejected);
    if (!inputs) return false;
    for (const auto& job:inputs->jobs) if (job.metal_gate_tree) {
        auto net=std::find_if(routes.begin(),routes.end(),[&](const auto& r){return r.name==job.name;});
        if (net==routes.end() || !connected_on_placement(*net,job)) return false;
    }
    return true;
}

const n7::RowGeometry& routing_detail::row_devices(const n7::RowRouteInputs& prepared) {
    return prepared.devices;
}

Tracks routing_detail::row_grid(const Placement& p,const Config& cfg,const n7::RowRouteInputs& prepared) {
    const auto& devices=prepared.devices;
    const auto& jobs=row_jobs(prepared);
    Tracks grid(n7::last_column(p),cfg.rows,cfg.max_metal_layer);
    grid.static_m0_protection=cfg.static_m0_protection;
    grid.variable_via0=!cfg.negotiated_routing;
    grid.capture_donors=cfg.snapshots!=nullptr;
    grid.devices_layout=&p;
    // Keep the actual 40 nm M2 end enclosure, including snapped VIA2 axes.
    for (int z:{4,6}) {
        if (z>=grid.levels) continue;
        for (int c=0;c<=grid.last;c+=2) {
            auto cut=n7::footprint(c,0,z,n7::width(p),cfg.rows*n7::height);
            auto pad=n7::footprint(c,0,5,n7::width(p),cfg.rows*n7::height);
            int center=(cut.left+cut.right)/2;
            if (center-pad.left>=80 && pad.right-center>=80) continue;
            for (int t=0;t<=grid.top;t+=2) Tracks::mark(grid.blocked,grid.index({c,t,z}));
        }
    }
    // A minimum-area M2 pad must fit inside the cell.
    if (grid.levels>5 && n7::width(p)<368)
        for (int c=0;c<=grid.last;++c) for (int t=0;t<=grid.top;++t)
            Tracks::mark(grid.blocked,grid.index({c,t,5}));
    for (int t=0;t<=grid.top;++t) {
        int cy=n7::y(t),h=cfg.rows*n7::height;
        for (int c=0;c<=grid.last;c+=2) {
            if (cy<120 || cy>h-120) Tracks::mark(grid.blocked,grid.index({c,t,2}));
            // VIA1 needs 30 nm of M1 beyond either end of its 20 nm cut.
            if (grid.levels>4 && (cy<80 || cy>h-80))
                Tracks::mark(grid.blocked,grid.index({c,t,4}));
        }
    }
    for (auto& job:jobs) for (auto& group:job.contacts) for (Node n:group) {
        auto contact=n7::footprint(n.col,n.track,0,n7::width(p),cfg.rows*n7::height);
        for (auto fixed:devices.boxes) if (fixed.layer==179 && fixed.mask==270 &&
            n7::track_conflict(contact,fixed)) Tracks::mark(grid.blocked,grid.index({n.col,n.track,0}));
    }
    auto pairs=std::make_shared<std::set<std::pair<int,int>>>();
    for (const auto& e:prepared.endpoints) {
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
    return grid;
}

std::vector<NetRoute> n7::route_whole(const Cell& cell,const Placement& p,const Config& cfg,unsigned seed,std::chrono::steady_clock::time_point deadline,SatRoute* fallback,bool* exhausted,bool* cpo_rejected,std::shared_ptr<const RowRouteInputs> prepared,WindowBudget* window,RouteEffort effort,const std::atomic<bool>* cancel,placement::RouteConflict* conflict,const std::vector<NetRoute>* prior) {
    auto cancelled=[&]{return cancel && cancel->load(std::memory_order_relaxed);};
    if (cancelled()) {
        if (fallback) *fallback={SatStatus::Timeout,"cancelled",{},{}};
        return {};
    }
    if (!fallback && !cfg.negotiated_routing)
        deadline=std::min(deadline,std::chrono::steady_clock::now()+route_budget(effort).wall);
    if (window) window->rows.clear();
    if (!prepared) {
        bool rejected=false;
        prepared=prepare_row_route(cell,p,cfg,rejected);
        if (cpo_rejected) *cpo_rejected=rejected;
        if (!prepared) {
            if (rejected && fallback) {fallback->status=SatStatus::Unsat;fallback->detail="mandatory double MP";}
            return {};
        }
    }
    const auto& jobs=row_jobs(*prepared);
    auto grid=row_grid(p,cfg,*prepared);
    grid.deadline=deadline;
    grid.cancel=cancel;
    BranchFailures failures;
    if (std::getenv("STDGEN_TRACE_BRANCH_FAILURES")) grid.failures=&failures;
    if (grid.failures) for (const auto& job:jobs) {
        std::ostringstream line;
        line<<"branch-terminals net="<<job.name<<" groups_nm=";
        for (const auto& group:job.contacts) {
            for (size_t i=0;i<group.size();++i) {
                if (i) line<<'|';
                line<<n7::x(group[i].col)/2.0<<','<<n7::y(group[i].track)/2.0;
            }
            line<<';';
        }
        if (job.external) line<<"PORT";
        search_log(line.str());
    }
    const int w=n7::width(p), h=cfg.rows*n7::height;
    std::vector<NetRoute> result;
    if (fallback) {
        *fallback=solve_sat(sat_grid(grid,jobs,p),deadline,cancel);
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
        RouteDiagnostics diagnostics;
        bool repair=cfg.sat_fallback && window && window->remaining>0;
        if (repair) grid.diagnostics=&diagnostics;
        result=run_population(grid,jobs,seed,true,exhausted,effort,conflict,prior);
        auto missing=std::count_if(result.begin(),result.end(),[](const NetRoute& n){return !n.connected;});
        if (cfg.sat_fallback) {
            int short_stems=0;
            for (const auto& route:result) for (auto b:routed_metals(route,w,h))
                short_stems+=b.layer==31 && b.top-b.bottom==200;
            search_log("population-geometry connected=",result.size()-missing," jobs=",result.size(),
                       " md_bridges=",prepared->md_bridges," short_m1=",short_stems);
        }
        const auto begin=std::chrono::steady_clock::now();
        if (repair && !cancelled() && !result.empty() && missing<=3 && (missing || !diagnostics.invalid_cut_rows.empty()) &&
            begin<window->deadline) {
            --window->remaining;
            auto sat=repair_window(grid,jobs,p,result,diagnostics,
                std::min(window->deadline,begin+std::chrono::seconds(std::min(15,cfg.sat_seconds))));
            window->elapsed+=std::chrono::steady_clock::now()-begin;
            search_log("window-result status=",int(sat.status)," ",sat.detail);
            if (sat.status==SatStatus::Sat) {
                window->rows=std::move(sat.rows);
                return std::move(sat.tracks);
            }
        }
    }
    for (const auto& [key,sample]:failures.edges) {
        const auto& [net,i,j,reason]=key;
        std::ostringstream line;
        line<<"branch-failure net="<<net<<" edge="<<i<<","<<j<<" reason="<<reason
                 <<" count="<<sample.count;
        if (sample.cuts) for (Node node:{sample.cuts->first,sample.cuts->second}) {
            auto box=n7::footprint(node.col,node.track,node.z,w,h);
            line<<" cut="<<box.layer<<","<<box.mask<<","<<(box.left+box.right)/4.0
                     <<","<<(box.bottom+box.top)/4.0;
        }
        search_log(line.str());
    }
    return result;
}

} // namespace stdgen
