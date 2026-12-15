#include "placement/routed_refinement.hpp"
#include "placement/layout_key.hpp"
#include "placement/row_compaction.hpp"
#include "placement/route_feedback.hpp"
#include "placement/sa_global.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include "search_log.hpp"
#include <map>
#include <set>

namespace stdgen::placement {
namespace {
using Clock=Config::Clock;
using namespace std::chrono_literals;

// A complete forest still offers opportunities at the terminals of long
// trees. Reuse the same contact and diffusion edits as for a partial tree.
RouteConflict wire_pressure(const std::vector<NetRoute>& forest) {
    RouteConflict pressure;
    for (const auto& net:forest) if (!net.edges.empty()) {
        const int weight=net.edges.size()>12 ? 12:1;
        for (const auto& t:net.terminals)
            pressure.sites.push_back({net.name,{},t.col,t.y/18,0,false,{},weight});
    }
    return pressure;
}
}

bool distributed_parallel_banks(const Placement& p) {
    using Bank=std::tuple<bool,std::string_view,std::string_view,std::string_view>;
    std::map<Bank,std::map<int,int>> counts;
    for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band) {
        const auto& f=d.fet;
        auto [a,b]=std::minmax(f.source,f.drain);
        ++counts[{f.pmos,f.gate,a,b}][d.row];
    }
    for (const auto& item:counts) {
        const auto& rows=item.second;
        if (std::count_if(rows.begin(),rows.end(),[](const auto& r){return r.second>1;})<2)
            return false;
    }
    return !counts.empty();
}

void refine_routed(const Cell& cell,const Config& cfg,const PlacementFeedback& feedback,
                   const std::optional<Placement>& winner,unsigned seed,const PublishRoute& publish) {
    using n7::RouteEffort;
    if (!winner || !winner->route_seeds || !feedback.refinement_floor) return;
    const auto deadline=feedback.deadline;
    unsigned iteration=0;
    auto reroute=[&](const Placement& p,RouteEffort effort,unsigned trial_seed,Clock::time_point end) {
        if (Clock::now()>=end || n7::width(p)>n7::width(*winner)) return;
        bool rejected=false;
        auto inputs=n7::prepare_row_route(cell,p,cfg,rejected);
        std::string evidence;
        if (!inputs || n7::compulsory_cut_failure(*inputs,evidence)) return;
        RouteConflict result;
        const auto* prior=effort==RouteEffort::Compete ? nullptr:p.route_seeds.get();
        auto routes=n7::route_whole(cell,p,cfg,trial_seed,end,nullptr,nullptr,nullptr,inputs,nullptr,
                                    effort,nullptr,&result,prior);
        if (!routes.empty() && !result.missing) publish(p,routes,trial_seed);
    };
    // The primary search has finished. Trials always read a stable copy,
    // since publish can replace the incumbent after each physical check.
    // In distributed banks a short trunk may concentrate the drive of
    // many fingers on one tap. Preserve the first forest's current paths
    // in equal-area edits. Width contraction still takes precedence.
    const bool preserve_taps=distributed_parallel_banks(*winner);
    const auto compete_end=std::min(deadline,Clock::now()+1400ms);
    for (unsigned i=0;!preserve_taps && i<3 && Clock::now()<compete_end;++i) {
        const auto parent=*winner;
        reroute(parent,RouteEffort::Compete,seed+3+i,std::min(compete_end,Clock::now()+460ms));
    }
    const auto end=std::min(deadline,Clock::now()+3s);
    std::set<std::tuple<LayoutKey,int,int>> checked;
    auto admit=[&](const Placement& p) {
        return checked.emplace(layout_key(p),p.md_bridge,p.signal_bridge_row).second;
    };
    auto retry=[&](const Placement& p) {
        if (Clock::now()>=end || !admit(p)) return;
        reroute(p,RouteEffort::Local,seed+(++iteration),std::min(end,Clock::now()+120ms));
    };
    for (int pass=0;pass<3 && !cfg.fixed_width_nm && Clock::now()<end;++pass) {
        const auto parent=*winner;
        admit(parent);
        if (parent.width-2>=*feedback.refinement_floor) {
            for (const auto& p:refinement_batch(cell,cfg,parent,parent.width-2,12,end)) retry(p);
            if (winner->width<parent.width) continue;
        }
        if (preserve_taps || !parent.fixed_cpo.empty()) break;
        const auto& forest=*parent.route_seeds;
        auto candidates=feedback.repair_candidates(cell,cfg,parent,wire_pressure(forest),forest,end);
        for (size_t i=0;i<candidates.size() && i<18;++i) retry(candidates[i].placement);
        if (Clock::now()<end) {
            for (const auto& p:refinement_batch(cell,cfg,parent,parent.width,12,end)) retry(p);
            for (auto& p:diffusion_phases(parent,seed+pass,10)) {
                p.md_bridge=p.signal_bridge_row=-1;
                retry(p);
            }
        }
        if (winner->route_seeds==parent.route_seeds) break;
    }
    const auto best=*winner;
    if (!preserve_taps) reroute(best,RouteEffort::Refine,seed,deadline);
    search_log("routed-refinement layouts=",iteration);
}
}
