#include "routing/single_row_search.hpp"
#include "routing/single_row_contacts.hpp"
#include "tech/tsmc7/channel.hpp"
#include "tech/tsmc7/gate_coloring.hpp"
#include "tech/tsmc7/native_contacts.hpp"
#include <iostream>

namespace stdgen {
using namespace routing_detail;
namespace {
using Clock=std::chrono::steady_clock;
// Rank planned contact variants by the work the router actually sees after
// local MP straps and an optional shared MD have joined their terminals.
static auto trial_rank(const Cell& cell,const Placement& p) {
    std::vector<int> cuts(p.width+2);
    int branches=0,length=0;
    for (const auto& job:build_jobs(cell,p,false)) {
        int left=p.width,right=0;
        for (const auto& group:job.contacts) {
            int lo=p.width,hi=0;
            for (auto pt:group) {lo=std::min(lo,pt.col);hi=std::max(hi,pt.col);}
            left=std::min(left,hi);right=std::max(right,lo);
        }
        branches+=int(job.contacts.size())-1+job.external;
        if (right>left) {++cuts[left];--cuts[right];length+=right-left;}
    }
    int active=0,peak=0,over=0;
    for (int d:cuts) {active+=d;peak=std::max(peak,active);over+=std::max(0,active-4);}
    return std::make_tuple(branches,over,peak,length);
}

template<class Probe>
static void search_block_orders(const Cell& cell,const std::vector<Placement>& orders,
                                std::chrono::steady_clock::time_point deadline,Probe&& probe) {
    using Rank=std::tuple<int,int,int,int>;
    std::map<int,std::multimap<Rank,Placement>> widths;
    std::set<std::pair<Row,Row>> seen;
    for (const auto& order:orders) {
        if (std::chrono::steady_clock::now()>=deadline) return;
        if (n7::long_od_gaps(order) || !n7::supply_gates_connected(order)) continue;
        if (!seen.emplace(row_columns(order.n),row_columns(order.p)).second) continue;
        n7::RowGeometry devices;
        n7::draw(devices,order,{});
        std::string reason;
        if (!n7::budget_od(devices,order,reason)) continue;
        auto& bucket=widths[n7::width(order)];
        for (auto p:contact_variants(order)) {
            auto rank=trial_rank(cell,p);
            if (bucket.size()>=96 && rank>=bucket.rbegin()->first) continue;
            bucket.emplace(rank,std::move(p));
            if (bucket.size()>96) bucket.erase(std::prev(bucket.end()));
        }
    }
    auto take=[&](auto& bucket) {
        auto p=std::move(bucket.begin()->second);
        bucket.erase(bucket.begin());
        return probe(std::move(p));
    };
    std::map<int,unsigned> visited;
    // Get a connected witness across widths first. With one in hand,
    // revisit slimmer neighbors without consuming the publication budget.
    for (int round=0;round<96;++round) for (auto it=widths.begin();it!=widths.end();++it) {
        if (Clock::now()>=deadline) return;
        if (it->second.empty()) continue;
        ++visited[it->first];
        if (!take(it->second)) continue;
        auto refine_end=std::min(deadline,Clock::now()+std::chrono::seconds(10));
        for (auto narrow=std::make_reverse_iterator(it);narrow!=widths.rend() && Clock::now()<refine_end;++narrow) {
            auto slice=std::min(refine_end,Clock::now()+std::chrono::seconds(2));
            // Tied contact ranks often differ only by one MD phase. Sample
            // across the ranking before examining adjacent variants.
            std::array<std::vector<Placement>,4> lanes;
            unsigned rank=visited[narrow->first];
            for (auto& entry:narrow->second) lanes[rank++%lanes.size()].push_back(std::move(entry.second));
            bool found=false;
            for (const auto& lane:lanes) {
                for (const auto& candidate:lane) {
                    if (Clock::now()>=slice) break;
                    if (probe(candidate)) {found=true;break;}
                }
                if (found || Clock::now()>=slice) break;
            }
        }
        return;
    }
}


bool color_contacts(Placement& p,const Config& cfg,const std::vector<NetRoute>& nets) {
    n7::GateContext context(p,cfg.library_neighbors);
    auto gates=n7::routed_gates(nets);
    n7::GateSites md;
    for (const auto& net:nets) for (auto pt:net.terminals) if (!(pt.col%2)) md.emplace_back(pt.col,pt.y/18);
    std::sort(md.begin(),md.end());
    md.erase(std::unique(md.begin(),md.end()),md.end());
    std::vector<n7::GateVia> holes;
    for (auto [c,t]:md) holes.push_back({n7::x(c),n7::y(t),16,16});
    auto family=n7::assign_gates(context,gates,std::move(holes));
    if (!family.valid) return n7::try_md_family(context,gates,md,p);
    p.gate_vd_columns=std::move(family.vd);
    return true;
}
}

std::optional<n7::RowGeometry> route_single_row_blocks(const Cell& cell,const Config& cfg,
                           const std::vector<Placement>& orders,Placement& packed,std::vector<NetRoute>& result) {
    const auto start=Clock::now();
    const auto end=cfg.seconds ? start+std::chrono::seconds(std::max(1,3*cfg.seconds/4)) : Clock::time_point::max();
    std::optional<n7::RowGeometry> geometry;
    auto accept=[&](const Placement& p,const std::vector<NetRoute>& nets) {
        auto g=n7::single_row_geometry(cell,p,nets);
        if (!g) return false;
        packed=p;result=nets;geometry=std::move(g);
        return true;
    };
    // Try the DP width with alternate diffusion trails before spending
    // routing work on wider orders. Keep this initial channel probe bounded.
    const int target=n7::width(packed);
    const auto compact_end=std::min(end,start+std::chrono::seconds(10));
    std::set<std::pair<Row,Row>> seen;
    for (const auto& base:orders) {
        if (Clock::now()>=compact_end || geometry || target>48*n7::pitch) break;
        if (n7::width(base)!=target || !seen.emplace(row_columns(base.n),row_columns(base.p)).second) continue;
        if (n7::long_od_gaps(base) || !n7::supply_gates_connected(base)) continue;
        for (auto p:contact_variants(base)) {
            if (Clock::now()>=compact_end) break;
            auto jobs=n7::channel_contacts(cell,p);
            n7::route_channel(p,jobs,350,nullptr,1,nullptr,accept,cfg.library_neighbors);
            if (geometry) break;
        }
    }
    if (!geometry) search_block_orders(cell,orders,end,[&](Placement p) {
        auto jobs=build_jobs(cell,p,false);
        bool accepted=false;
        single_row_contacts(jobs,p,[&](const auto& fixed) {
            return single_row_trunks(p,fixed,[&](auto placed,auto nets) {
                std::vector<const NetRoute*> owners;
                for (const auto& n:nets) owners.push_back(&n);
                if (n7::plan_cuts(owners,n7::width(placed),true).violations ||
                    !color_contacts(placed,cfg,nets)) return false;
                accepted=accept(placed,nets);
                return accepted;
            });
        },64);
        return accepted;
    });
    if (geometry) std::cout<<"H240 verified single row: "<<n7::width(packed)/n7::pitch<<" CPP"<<std::endl;
    return geometry;
}
}
