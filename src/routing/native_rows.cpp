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
            else parent[root(it->second)]=root(*first);
        }
        if (!first) return false;
    }
    if (job.external && !nodes.count({route.pin.col,route.pin.y/18,route.pin.z})) return false;
    for (size_t i=1;i<parent.size();++i) if (root(i)!=root(0)) return false;
    return true;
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
        search_log("CPO.R.7 mandatory double MP axis_nm=",end.axis/2.0," cut_y_nm=",end.cut_y/2.0);
        return {};
    }
    return inputs;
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
    const auto& devices=prepared->devices;
    const auto& jobs=row_jobs(*prepared);
    Tracks grid(n7::last_column(p),cfg.rows,cfg.max_metal_layer);
    grid.static_m0_protection=cfg.static_m0_protection;
    grid.variable_via0=!cfg.negotiated_routing;
    grid.deadline=deadline;
    grid.cancel=cancel;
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
