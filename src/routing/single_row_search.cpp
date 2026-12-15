#include "routing/single_row_search.hpp"
#include "tech/tsmc7/diffusion_seams.hpp"
#include "search_log.hpp"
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

// A narrow channel lane starts half a pitch away from the LEF axes.
// Reprint V1, M1 enclosures, M2 and labels together. A common translation
// cannot merge two independent lanes onto one axis.
static std::optional<n7::RowGeometry> aligned_geometry(const Cell& cell,Placement& p,
        const std::vector<NetRoute>& nets,Clock::time_point until) {
    if (!p.narrow_m2_tracks || p.isolated_m2_y) return n7::single_row_geometry(cell,p,nets);
    const n7::TopMetal top(nets,n7::width(p));
    if (top.tracks.empty()) return n7::single_row_geometry(cell,p,nets);
    if (top.tracks.size()>1) return {};
    const int t=*top.tracks.begin();
    for (int track:{t,t+2,t-2,t+4,t-4,t+6,t-6}) {
        if (Clock::now()>=until) break;
        if (track<2 || track>8) continue;
        p.isolated_m2_y=n7::y(track);
        if (auto g=n7::single_row_geometry(cell,p,nets)) return g;
    }
    p.isolated_m2_y=0;
    return {};
}

static std::optional<n7::RowGeometry> route_orders(const Cell& cell,const Config& cfg,
                           const std::vector<Placement>& orders,Placement& packed,std::vector<NetRoute>& result,
                           bool require_aligned=false) {
    const auto start=Clock::now();
    const auto end=cfg.deadline==Clock::time_point::max() ? cfg.deadline : start+(cfg.deadline-start)*3/4;
    std::optional<n7::RowGeometry> geometry;
    auto accept=[&](Placement p,const std::vector<NetRoute>& nets) {
        auto g=require_aligned ? aligned_geometry(cell,p,nets,cfg.deadline) : n7::single_row_geometry(cell,p,nets);
        if (!g) return false;
        packed=std::move(p);result=nets;geometry=std::move(g);
        return true;
    };
    // Try the DP width with alternate diffusion trails before spending
    // routing work on wider orders. Keep this initial channel probe bounded.
    const int target=n7::width(packed);
    const auto compact_end=std::min(end,start+std::chrono::seconds(10));
    // On aligned continuous trails try unbridged M0/M1 first. Omitting
    // M2 trunks shrinks the initial channel model substantially. The normal
    // bridged and M2 searches below still run if this probe does not close.
    if (packed.from_row_trails && target<=48*n7::pitch) {
        for (size_t i=0;i<std::min<size_t>(orders.size(),3);++i) {
            auto p=orders[i];
            if (n7::width(p)!=target || p.width!=2*int(p.n.size()) || p.n.size()!=p.p.size()) continue;
            p.flexible_contacts=p.plan_contacts=p.gate_strap_access=true;
            auto jobs=n7::channel_contacts(cell,p);
            std::stable_sort(jobs.begin(),jobs.end(),[](const auto& a,const auto& b) {
                return a.contacts.size()>b.contacts.size();
            });
            const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(compact_end-Clock::now()).count();
            if (ms<=0) break;
            std::vector<int> conflicts;
            n7::route_channel(p,jobs,std::min<int64_t>(1500,ms),&conflicts,0,nullptr,accept,cfg.library_neighbors,
                              n7::ChannelVias::Sparse);
            if (geometry) return geometry;
        }
    }
    // Large aligned blocks separated by PODE breaks often offer many
    // optional MD bridges. Sample different orders without bridges before
    // enumerating all bridges on one order. Charge the probes to the same
    // compact slice and keep time for the ordinary contact alternatives.
    std::set<std::pair<Row,Row>> unbridged;
    if (!geometry && target<=48*n7::pitch && packed.n.size()>4 &&
        packed.n.size()==packed.p.size() && packed.width>2*int(packed.n.size()) &&
        std::equal(packed.n.begin(),packed.n.end(),packed.p.begin(),[](const auto& n,const auto& h) {
            return n.x==h.x && n.fet.gate==h.fet.gate;
        })) {
        const auto until=start+(compact_end-start)*4/5;
        for (const auto& order:orders) {
            if (Clock::now()>=until || geometry || unbridged.size()>=12) break;
            if (n7::width(order)!=target || order.md_bridge>=0 ||
                order.gap_strap[0]>=0 || order.gap_strap[1]>=0 ||
                n7::long_od_gaps(order) || !n7::supply_gates_connected(order) ||
                !unbridged.emplace(row_columns(order.n),row_columns(order.p)).second) continue;
            auto p=order;
            p.flexible_contacts=p.plan_contacts=p.gate_strap_access=true;
            auto jobs=n7::channel_contacts(cell,p);
            const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(until-Clock::now()).count();
            if (ms<=0) break;
            n7::route_channel(p,jobs,std::min<int64_t>(850,ms),nullptr,1,nullptr,accept,cfg.library_neighbors,
                              n7::ChannelVias::Sparse);
        }
    }
    std::set<std::pair<Row,Row>> seen;
    for (const auto& base:orders) {
        if (Clock::now()>=compact_end || geometry || target>48*n7::pitch) break;
        if (n7::width(base)!=target) continue;
        auto [key,added]=seen.emplace(row_columns(base.n),row_columns(base.p));
        if (!added) continue;
        if (n7::long_od_gaps(base) || !n7::supply_gates_connected(base)) continue;
        const bool tried=unbridged.count(*key);
        for (auto p:contact_variants(base)) {
            if (Clock::now()>=compact_end) break;
            if (tried && p.md_bridge<0 && p.gap_strap[0]<0 && p.gap_strap[1]<0) continue;
            auto jobs=n7::channel_contacts(cell,p);
            const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(compact_end-Clock::now()).count();
            if (ms<=0) break;
            n7::route_channel(p,jobs,std::min<int64_t>(350,ms),nullptr,1,nullptr,accept,cfg.library_neighbors,
                              n7::ChannelVias::Sparse);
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
    return geometry;
}

std::optional<n7::RowGeometry> route_single_row_blocks(const Cell& cell,const Config& cfg,
                           const std::vector<Placement>& orders,Placement& packed,std::vector<NetRoute>& result) {
    auto geometry=route_orders(cell,cfg,orders,packed,result);
    if (!geometry) return {};
    // The incumbent has already demonstrated a routable order. Try its legal
    // contractions with fresh access plans before returning the original wires.
    const auto end=std::min(cfg.deadline,Clock::now()+std::chrono::seconds(90));
    while (!cfg.fixed_width_nm && Clock::now()<end) {
        auto options=n7::compact_diffusion_seams(packed,1,false);
        std::stable_sort(options.begin(),options.end(),[](const auto& a,const auto& b){return a.width<b.width;});
        bool improved=false;
        for (const auto& option:options) {
            if (Clock::now()>=end) break;
            Config probe=cfg;
            probe.deadline=std::min(end,Clock::now()+std::chrono::seconds(30));
            Placement candidate=option;
            std::vector<NetRoute> routes;
            // Preserve the wider solution until a contraction also has a
            // usable track phase when the caller requested an abstract.
            auto next=route_orders(cell,probe,{option},candidate,routes,!cfg.h240_lef_kit.empty());
            search_log("single-row contraction parent_cpp=",option.compaction.parent_cpp,
                       " first_shifted_column=",option.compaction.cut," width_cpp=",n7::width(option)/n7::pitch,
                       " verified=",bool(next));
            if (next) {
                packed=std::move(candidate);result=std::move(routes);geometry=std::move(next);
                improved=true;break;
            }
        }
        if (!improved) break;
    }
    // Narrow channel lanes start half a pitch away from the LEF axes.
    // Align only a verified incumbent. Trying four axes on every rejected
    // SAT model can starve the placement search. Keep the original GDS
    // candidate if no compatible abstract can be found within the budget.
    if (packed.narrow_m2_tracks && !packed.isolated_m2_y) {
        const auto until=std::min(cfg.deadline,Clock::now()+std::chrono::seconds(6));
        auto align=[&](Placement p,const std::vector<NetRoute>& nets) {
            auto next=aligned_geometry(cell,p,nets,until);
            if (!next) return false;
            packed=std::move(p);
            result=nets;
            geometry=std::move(next);
            return true;
        };
        if (!n7::TopMetal(result,n7::width(packed)).tracks.empty() && !align(packed,result)) {
            // Reconsider the landing choices at the same width. First
            // eliminate the jumper, then allow a different isolated lane.
            bool aligned=false;
            for (int jumpers:{0,1}) {
                for (auto p:contact_variants(packed)) {
                    const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(until-Clock::now()).count();
                    if (ms<=0 || aligned) break;
                    auto jobs=n7::channel_contacts(cell,p);
                    auto routes=n7::route_channel(p,jobs,std::min<int64_t>(750,ms),nullptr,jumpers,nullptr,align,cfg.library_neighbors);
                    if (!routes.empty()) aligned=true;
                }
                if (aligned) break;
            }
            if (!aligned) search_log("single-row M2 alignment unresolved; check LEF export");
        }
    }
    std::cout<<"H240 verified single row: "<<n7::width(packed)/n7::pitch<<" CPP"<<std::endl;
    return geometry;
}
}
