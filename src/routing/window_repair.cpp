#include "search_log.hpp"
#include "routing/detail.hpp"
#include "tech/tsmc7/sat_router.hpp"
#include <iostream>

namespace stdgen::routing_detail {
namespace {
using namespace n7;
using Clock=std::chrono::steady_clock;

CutPlan row_plan(const std::vector<NetRoute>& routes,int r,int w) {
    auto nets=device_access(routes,r);
    std::vector<const NetRoute*> owners;
    for (const auto& n:nets) owners.push_back(&n);
    return native_cuts(owners,w);
}
using Bounds=RouteDiagnostics::Failure;

// Rank blockers from branch witnesses ahead of nets with occupied sites
// in the failed terminal region. Keep the remaining routing trees fixed.
std::set<size_t> active_nets(const Tracks& grid,const std::vector<Job>& jobs,
        const std::vector<NetRoute>& routes,const RouteDiagnostics& diagnostics,Bounds& area) {
    std::set<size_t> active,blockers;
    for (size_t i=0;i<jobs.size();++i) {
        // A port without an M1 pin is incomplete even if its device tree
        // is connected. Only internal nets can freeze a missing pin.
        if (routes[i].connected && (!jobs[i].external || routes[i].pin.z==3)) continue;
        active.insert(i);
        auto f=diagnostics.nets.find(jobs[i].name);
        if (f!=diagnostics.nets.end()) {
            blockers.insert(f->second.blockers.begin(),f->second.blockers.end());
            if (f->second.right>=0) {
                area.include({f->second.left,12*f->second.first_row,0});
                area.include({f->second.right,12*f->second.last_row,0});
            }
        }
    }
    if (active.size()>3) return {};
    if (active.empty()) {
        CutRows rows(grid.physical_rows);
        for (size_t i=0;i<routes.size();++i) record_cut_route(rows,routes[i],i);
        for (int r:diagnostics.invalid_cut_rows) {
            auto witness=row_witness(rows[r],r,x(grid.last)+pitch);
            for (auto [i,n]:witness) {active.insert(i);area.include(n);}
            // A failed final CM0 pattern can be arc consistent. Seed the
            // window at a real owner transition on the affected row.
            if (witness.empty()) for (auto& [t,axis]:rows[r]) {
                auto a=std::adjacent_find(axis.begin(),axis.end(),[](const auto& l,const auto& h){
                    return l.second.owner!=h.second.owner;
                });
                if (a==axis.end()) continue;
                for (auto it:{a,std::next(a)}) {
                    active.insert(it->second.owner);area.include({it->first,global_track(r,t),1});
                }
                break;
            }
        }
    }
    if (active.empty() || active.size()>8) return {};
    auto include_job=[&](size_t i) {
        for (const auto& group:jobs[i].contacts) for (Node n:group) area.include(n);
    };
    for (auto i:active) include_job(i);
    std::vector<std::pair<int,size_t>> nearby;
    for (size_t i=0;i<routes.size();++i) if (!active.count(i)) {
        int distance=std::numeric_limits<int>::max();
        for (const auto& [a,b]:routes[i].edges) for (auto pt:{a,b}) {
            int r=pt.y/18/12;
            int dx=std::max({0,area.left-pt.col,pt.col-area.right});
            int dr=std::max({0,area.first_row-r,r-area.last_row});
            distance=std::min(distance,dx+12*dr);
        }
        if (blockers.count(i) || distance<=2) nearby.emplace_back(blockers.count(i)?-1:distance,i);
    }
    std::sort(nearby.begin(),nearby.end());
    for (auto [distance,i]:nearby) {
        if (active.size()>=8 || (distance>=0 && active.size()>=4)) break;
        active.insert(i);include_job(i);
    }
    area.left=std::max(0,area.left-2);area.right=std::min(grid.last,area.right+2);
    return active;
}
}

// Outside the active region keep the exact tree sites. A frozen M0
// conductor occupies its entire interval between printed cuts, including
// the otherwise unused track beyond its last routed vertex.
n7::SatRoute repair_window(Tracks grid,const std::vector<Job>& jobs,const Placement& p,
        const std::vector<NetRoute>& population,const RouteDiagnostics& diagnostics,Clock::time_point deadline) {
    using namespace n7;
    SatRoute skipped;
    skipped.status=SatStatus::Unsupported;
    Bounds area;
    auto active=active_nets(grid,jobs,population,diagnostics,area);
    if (active.empty()) return skipped;
    SatGrid::Window fixed;
    auto frozen=population;
    for (size_t i=0;i<jobs.size();++i) {
        if (active.count(i)) {frozen[i].edges.clear();frozen[i].terminals.clear();continue;}
        fixed.frozen.insert(i);
        for (auto [a,b]:frozen[i].edges) for (auto pt:{a,b})
            fixed.owners.emplace(grid.index({pt.col,pt.y/18,pt.z}),i);
        auto pin=frozen[i].pin;
        fixed.pins[i]=pin.z<0 ? -1:int(grid.index({pin.col,pin.y/18,pin.z}));
    }
    for (int r=0;r<grid.physical_rows;++r) {
        auto plan=row_plan(population,r,width(p));
        if (plan.violations) plan=row_plan(frozen,r,width(p));
        if (plan.violations) {skipped.detail="infeasible frozen CM0/VIA0 boundary";return skipped;}
        std::map<int,std::set<int>> cuts;
        for (auto cut:plan.cuts) cuts[global_track(r,cut.track)].insert((cut.center-x(0))/(pitch/2));
        for (int t=r*12;t<(r+1)*12;++t) if (signal_track(t)) {
            int begin=0;
            auto protect=[&](int end) {
                bool occupied=false;
                for (int c=begin;c<end;++c) occupied|=fixed.owners.count(grid.index({c,t,1}))!=0;
                if (occupied) {
                    if (begin) fixed.cuts[{t,begin-1}]=true;
                    if (end<=grid.last) fixed.cuts[{t,end}]=true;
                    for (int c=begin;c<end;++c) fixed.cuts[{t,c}]=false;
                }
                begin=end+1;
            };
            for (int end:cuts[t]) protect(end);
            protect(grid.last+1);
            for (int c=0;c<=grid.last;++c) {
                if (c<area.left || c>area.right || r<area.first_row || r>area.last_row)
                    fixed.cuts[{t,c}]=cuts[t].count(c);
                int v=grid.index({c,t,2});
                if (fixed.owners.count(v)) fixed.offsets[v]=plan.via_shift(c,local_track(t));
            }
        }
    }
    Tracks bounded=grid;
    for (int t=0;t<=grid.top;++t) for (int c=0;c<=grid.last;++c) {
        if (c>=area.left && c<=area.right && t/12>=area.first_row && t/12<=area.last_row) continue;
        for (int z=0;z<grid.levels;++z) {
            int v=grid.index({c,t,z});
            if (!fixed.owners.count(v)) Tracks::mark(bounded.blocked,v);
        }
    }
    auto graph=sat_grid(bounded,jobs,p);
    graph.window=std::move(fixed);
    search_log("window-repair active=",active.size()," frozen=",graph.window->frozen.size(),
               " cols=",area.left,"..",area.right," rows=",area.first_row,"..",area.last_row);
    auto sat=solve_sat(graph,deadline,grid.cancel);
    if (sat.status==SatStatus::Sat) {
        auto merged=population;
        for (size_t i:active) merged[i]=std::move(sat.tracks.at(i));
        try {verify_negotiated_routes(grid,merged);}
        catch (const std::logic_error& e) {
            sat.status=SatStatus::Error;sat.detail=e.what();sat.rows.clear();sat.tracks.clear();return sat;
        }
        sat.tracks=std::move(merged);
    }
    return sat;
}
}
