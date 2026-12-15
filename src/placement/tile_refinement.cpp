#include "placement/layout_key.hpp"
#include "placement/sa_global.hpp"
#include "placement/row_compaction.hpp"
#include "placement/route_feedback.hpp"
#include "search_log.hpp"
#include "placement/partition_tiles.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include <algorithm>
#include <set>

namespace stdgen::placement {
namespace {
// Keep an entire tree only if every landing moves by the same amount.
// A shift may invalidate a via, pin or boundary pad even in that case.
// The normal destination replay must therefore revalidate all donors.
std::shared_ptr<const std::vector<NetRoute>> translate_forest(
        const std::vector<NetRoute>& forest,const std::vector<int>& shifts,int width) {
    auto out=std::make_shared<std::vector<NetRoute>>();
    for (const auto& tree:forest) {
        if (!tree.connected || tree.terminals.empty()) continue;
        std::optional<int> shift;
        bool valid=true;
        for (auto pt:tree.terminals) {
            size_t row=pt.y/(18*12);
            if (row>=shifts.size() || (shift && *shift!=shifts[row])) {valid=false;break;}
            shift=shifts[row];
        }
        if (!valid || !shift) continue;
        auto move=[&](Point& pt) {
            pt.col+=*shift;
            pt.x=pt.col*(n7::pitch/4);
            valid &= pt.col>=0 && pt.col<=width;
        };
        auto copy=tree;
        if (copy.pin.z>=0) move(copy.pin);
        for (auto& pt:copy.terminals) move(pt);
        for (auto& [a,b]:copy.edges) {move(a);move(b);}
        for (auto& branch:copy.paths) for (auto& pt:branch) move(pt);
        if (valid) out->push_back(std::move(copy));
    }
    return out;
}

// Rebuild movable blocks from the accepted geometry. Keep each column
// intact, cutting only across whitespace or a shared supply on both
// polarities. Neither a functional diffusion nor a paired gate is split.
void regroup(const Cell& cell,Config cfg,const Placement& parent,int width,size_t limit,
             Config::Clock::time_point end,std::vector<Placement>& pool) {
    if (cfg.rows<2 || width<2 || width%2 || Config::Clock::now()>=end) return;
    BlockAlternatives groups;
    std::vector<int> rows;
    for (int r=0;r<cfg.rows;++r) {
        auto row=n7::row_view(parent,r);
        std::map<int,std::vector<Placed>> columns;
        for (auto band:{&row.n,&row.p}) for (auto& d:*band) columns[d.x].push_back(d);
        int origin=-1,prev=-4;
        bool rails=false;
        for (auto& [x,ds]:columns) {
            bool seam=rails && ds.size()==2;
            for (auto& d:ds) seam&=n7::rail(d.flipped ? d.fet.source:d.fet.drain);
            if (x!=prev+2 || seam) {
                origin=x;
                groups.emplace_back().emplace_back(Placement{{},{},2});
                rows.push_back(r);
            }
            rails=ds.size()==2;
            auto& group=groups.back().front();
            group.width=x-origin+2;
            for (auto& d:ds) {
                d.x-=origin;
                rails&=n7::rail(d.flipped ? d.fet.drain:d.fet.source);
                (d.fet.pmos ? group.p:group.n).push_back(d);
            }
            prev=x;
        }
    }
    if (groups.size()<=size_t(cfg.rows)) return;
    // Constrain the existing SA to the requested printed width. Reuse
    // its bounded restarts and leave the owning cell's configuration intact.
    cfg.fixed_width_nm=(width/2+2)*(n7::pitch/2);
    PlacementFeedback budget{end,{}};
    auto opts=sa_candidates(cell,groups,rows,cfg,budget,unsigned(width),limit*3,{},true,false,false,true);
    search_log("global-regroup cpp=",width/2+2," blocks=",groups.size()," options=",opts.size());
    for (auto& option:opts) {
        auto& p=option.layout;
        p.packed_rows=true;
        p.route_seeds=parent.route_seeds;
        pool.push_back(std::move(p));
    }
}
} // namespace

std::vector<Placement> inset_tiles(const Placement& parent,int rows,int width,size_t limit,
                                   Config::Clock::time_point deadline) {
    if (rows<2 || !parent.route_seeds || !parent.fixed_cpo.empty() ||
        width>=parent.width || width<=0 || width%2) return {};
    std::vector<std::vector<int>> offsets;
    for (int r=0;r<rows;++r) {
        auto row=n7::row_view(parent,r);
        int start=parent.width,end=0;
        for (auto* side:{&row.n,&row.p}) for (const auto& d:*side) {
            start=std::min(start,d.x);
            end=std::max(end,d.x+2);
        }
        auto& shifts=offsets.emplace_back();
        for (int delta=-start;delta<=width-end;delta+=2) {
            if (Config::Clock::now()>=deadline) return {};
            auto test=row;
            test.width=width;
            for (auto* side:{&test.n,&test.p}) for (auto& d:*side) d.x+=delta;
            n7::RowGeometry g;
            n7::draw(g,test,{});
            std::string reason;
            if (n7::supply_gates_connected(test) && n7::budget_od(g,test,reason)) shifts.push_back(delta);
        }
        if (shifts.empty()) return {};
    }
    // Sweep a common horizontal displacement. Snap each row to the
    // nearest printable offset, so spanning nets can often move intact.
    std::set<std::vector<int>> seen;
    std::vector<Placement> candidates;
    for (int anchor=width-parent.width;anchor<=0 && Config::Clock::now()<deadline;anchor+=2) {
        std::vector<int> delta;
        for (const auto& row:offsets)
            delta.push_back(*std::min_element(row.begin(),row.end(),[&](int a,int b){
                return std::abs(a-anchor)<std::abs(b-anchor);
            }));
        if (!seen.insert(delta).second) continue;
        Placement p{parent.n,parent.p,width};
        p.packed_rows=true;
        p.reported_width=width+1;
        for (auto* side:{&p.n,&p.p}) for (auto& d:*side) d.x+=delta.at(d.row);
        p.route_seeds=translate_forest(*parent.route_seeds,delta,width);
        candidates.push_back(std::move(p));
    }
    std::stable_sort(candidates.begin(),candidates.end(),[](const Placement& a,const Placement& b){
        return a.route_seeds->size()>b.route_seeds->size();
    });
    if (candidates.size()>limit) candidates.resize(limit);
    return candidates;
}

// If replay kept nothing, a block may have carried an entire net to
// another column. Seed it only if replay on the new grid still leaves
// every unfinished terminal group an exit.
static void project_cold_start(const Cell& cell,const Config& cfg,Placement& p,
                               Config::Clock::time_point end) {
    bool rejected=false;
    auto in=n7::prepare_row_route(cell,p,cfg,rejected);
    if (!in) return;
    auto donors=std::make_shared<std::vector<NetRoute>>(*p.route_seeds);
    auto moved=n7::relocate_trees(*in,*donors);
    if (!moved || Config::Clock::now()>=end) return;
    RouteConflict replay;
    n7::route_whole(cell,p,cfg,0,end,nullptr,nullptr,nullptr,in,nullptr,
                    n7::RouteEffort::Replay,nullptr,&replay,donors.get());
    if (!replay.inherited || Config::Clock::now()>=end) return;
    for (const auto& site:replay.sites) if (site.sealed) return;
    search_log("refine-move trees=",moved," cpp=",p.width/2+2," from=0 to=",replay.inherited);
    p.route_seeds=std::move(donors);
}

std::vector<Placement> refinement_batch(const Cell& cell,const Config& cfg,const Placement& parent,
                                        int width,size_t limit,Config::Clock::time_point end) {
    if (!parent.route_seeds || !limit || cfg.fixed_width_nm || !cfg.fixed_devices.empty()) return {};
    if (width>parent.width) return {};
    auto pool=inset_tiles(parent,cfg.rows,width,limit,end);
    auto edits=compact_rows(parent,cfg.rows,width,2*limit,end);
    // Exclude the incumbent before replay and before spending a slot on
    // equal-width edits. A rigid inset may still carry a different forest.
    if (width==parent.width) {
        auto key=layout_key(parent);
        edits.erase(std::remove_if(edits.begin(),edits.end(),
                    [&](const auto& p){return layout_key(p)==key;}),edits.end());
    }
    pool.insert(pool.end(),std::make_move_iterator(edits.begin()),std::make_move_iterator(edits.end()));
    const size_t original=pool.size();
    if (width<parent.width && parent.fixed_cpo.empty())
        regroup(cell,cfg,parent,width,limit,end,pool);
    const size_t balanced=pool.size();
    if (width<parent.width && parent.fixed_cpo.empty()) {
        auto exchanges=exchange_rows(parent,cfg.rows,width,std::max<size_t>(12,limit*2),end);
        pool.insert(pool.end(),std::make_move_iterator(exchanges.begin()),std::make_move_iterator(exchanges.end()));
    }
    const size_t rethreaded=pool.size();
    if (width<parent.width && parent.fixed_cpo.empty()) {
        auto rebuilt=rethread_rows(cell,parent,cfg.rows,width,std::max<size_t>(12,limit*2),end);
        pool.insert(pool.end(),std::make_move_iterator(rebuilt.begin()),std::make_move_iterator(rebuilt.end()));
    }
    // The same placement may have different donors after a rigid shift.
    // Score what actually replays and retain just the best forest for it.
    using Rank=std::tuple<long long,int,int>;
    std::map<LayoutKey,std::pair<Rank,size_t>> unique;
    for (size_t i=0;i<pool.size() && Config::Clock::now()<end;++i) {
        auto& p=pool[i];
        p.plan_contacts=p.extend_pode=true;
        bool rejected=false;
        auto in=n7::prepare_row_route(cell,p,cfg,rejected);
        std::string reason;
        if (!in || n7::compulsory_cut_failure(*in,reason)) continue;
        if (i>=balanced) {
            if (n7::gate_landing_failure(*in,reason)) continue;
            auto donors=std::make_shared<std::vector<NetRoute>>(*p.route_seeds);
            if (n7::relocate_trees(*in,*donors)) p.route_seeds=std::move(donors);
        }
        RouteConflict replay;
        n7::route_whole(cell,p,cfg,0,end,nullptr,nullptr,nullptr,in,nullptr,
                        n7::RouteEffort::Replay,nullptr,&replay,p.route_seeds.get());
        auto demand=n7::repair_demand(*in,*p.route_seeds);
        // Compare global cut load and access scarcity together. A candidate
        // that moves a block can improve these even with fewer intact trees.
        Rank rank{3LL*n7::contact_demand(*in)+n7::routing_pressure(*in)-25LL*int(replay.inherited),
                  demand.second,-int(replay.inherited)};
        auto [it,added]=unique.try_emplace(layout_key(p),rank,i);
        if (!added && rank<it->second.first) it->second={rank,i};
    }
    std::vector<std::pair<Rank,size_t>> order;
    for (auto& e:unique) order.push_back(e.second);
    std::sort(order.begin(),order.end());
    std::vector<Placement> result;
    size_t regrouped=0;
    for (const auto& e:order) {
        if (e.second>=balanced) {
            search_log(e.second>=rethreaded ? "rethread-select cpp=":"exchange-select cpp=",width/2+2," slot=",result.size(),
                       " inherited=",-std::get<2>(e.first)," crosses=",signal_counts(pool[e.second]).crossings);
        } else if (e.second>=original) {
            ++regrouped;
            search_log("regroup-select cpp=",width/2+2," slot=",result.size(),
                       " crosses=",signal_counts(pool[e.second]).crossings);
        }
        // Keep the last slot untouched, including singleton batches.
        if (result.size()+1<std::min(limit,order.size()) &&
            std::get<2>(e.first)==0 && Config::Clock::now()<end)
            project_cold_start(cell,cfg,pool[e.second],end);
        result.push_back(std::move(pool[e.second]));
        if (result.size()==limit) break;
    }
    search_log("refine prior_cpp=",parent.width/2+2," target_cpp=",width/2+2,
               " proposed=",pool.size()," admitted=",order.size()," submitted=",result.size()," regrouped=",regrouped,
               " inherited=",order.empty()?0:-std::get<2>(order.front().first));
    return result;
}
} // namespace stdgen::placement
