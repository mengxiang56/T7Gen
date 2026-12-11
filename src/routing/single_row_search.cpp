#include "routing/single_row_search.hpp"
#include "routing/single_row_contacts.hpp"
#include "tech/tsmc7/channel.hpp"
#include "tech/tsmc7/islands.hpp"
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
                                std::chrono::steady_clock::time_point deadline,int width_limit,Probe&& probe) {
    using Rank=std::tuple<int,int,int,int>;
    std::array<std::map<int,std::multimap<Rank,Placement>>,2> cohorts;
    std::set<std::pair<Row,Row>> seen;
    for (const auto& order:orders) {
        if (std::chrono::steady_clock::now()>=deadline) return;
        if (n7::width(order)>=width_limit || n7::long_od_gaps(order) || !n7::supply_gates_connected(order)) continue;
        if (!seen.emplace(row_columns(order.n),row_columns(order.p)).second) continue;
        n7::RowGeometry devices;
        n7::draw(devices,order,{});
        std::string reason;
        if (!n7::budget_od(devices,order,reason)) continue;
        const int w=n7::width(order);
        auto& bucket=cohorts[!n7::first_stripe_edges(devices,w)][w];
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
    // Every width gets a trial in both edge populations before revisiting a
    // rank. A difficult first-stripe placement must not consume the entire
    // deadline while a recessed one at the same width is still untested.
    std::map<int,std::array<unsigned,2>> visited;
    for (const auto& cohort:cohorts)
        for (const auto& entry:cohort) visited.try_emplace(entry.first);
    int best_width=std::numeric_limits<int>::max();
    for (int round=0;round<96 && best_width==std::numeric_limits<int>::max();++round) {
        for (auto& [w,counts]:visited) {
            for (size_t i=0;i<cohorts.size();++i) {
                if (Clock::now()>=deadline) return;
                auto at=cohorts[i].find(w);
                if (at==cohorts[i].end() || at->second.empty()) continue;
                ++counts[i];
                if (take(at->second)) {best_width=w;break;}
            }
            if (best_width==w) break;
        }
    }
    if (best_width==std::numeric_limits<int>::max()) return;
    const auto refine_end=std::min(deadline,Clock::now()+std::chrono::seconds(10));
    for (auto it=std::make_reverse_iterator(visited.lower_bound(best_width));
         it!=visited.rend() && Clock::now()<refine_end;++it) {
        const int w=it->first;
        for (size_t i=0;i<cohorts.size();++i) {
            auto at=cohorts[i].find(w);
            if (at==cohorts[i].end()) continue;
            auto slice=std::min(refine_end,Clock::now()+std::chrono::seconds(2));
            std::array<std::vector<Placement>,4> lanes;
            unsigned rank=it->second[i];
            for (auto& entry:at->second) lanes[rank++%lanes.size()].push_back(std::move(entry.second));
            bool found=false;
            for (const auto& lane:lanes) {
                for (const auto& candidate:lane) {
                    if (Clock::now()>=slice) break;
                    if (probe(candidate)) {found=true;break;}
                }
                if (found || Clock::now()>=slice) break;
            }
            if (found) break;
        }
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
    const auto end=cfg.deadline==Clock::time_point::max() ? cfg.deadline : start+(cfg.deadline-start)*3/4;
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
            const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(compact_end-Clock::now()).count();
            if (ms<=0) break;
            n7::route_channel(p,jobs,std::min<int64_t>(350,ms),nullptr,1,nullptr,accept,cfg.library_neighbors);
            if (geometry) break;
        }
    }
    // The DP width is a witness, not a lower bound on independent trails.
    const int width_limit=geometry ? n7::width(packed) : std::numeric_limits<int>::max();
    const auto block_end=geometry ? std::min(end,Clock::now()+std::chrono::seconds(5)) : end;
    if (!geometry || width_limit>n7::diffusion_lower_bound(cell)) search_block_orders(cell,orders,block_end,width_limit,[&](Placement p) {
        auto jobs=build_jobs(cell,p,false);
        bool accepted=false;
        single_row_contacts(jobs,p,[&](const auto& fixed) {
            if (Clock::now()>=block_end) return true;
            return single_row_trunks(p,fixed,[&](auto placed,auto nets) {
                std::vector<const NetRoute*> owners;
                for (const auto& n:nets) owners.push_back(&n);
                if (n7::plan_cuts(owners,n7::width(placed)).violations ||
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
