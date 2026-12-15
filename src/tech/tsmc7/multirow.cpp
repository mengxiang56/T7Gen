#include "tech/tsmc7/wiring_cost.hpp"
#include "io/candidate_snapshot.hpp"
#include "placement/route_feedback.hpp"
#include "placement/routed_refinement.hpp"
#include "routing/contention.hpp"
#include "placement/layout_key.hpp"
#include "tech/tsmc7/islands.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include "tech/tsmc7/native_contacts.hpp"
#include "tech/tsmc7/sat_router.hpp"
#include "tech/tsmc7/search_checkpoint.hpp"
#include "tech/tsmc7/gate_coloring.hpp"
#include "search_log.hpp"
#include <charconv>
#include <condition_variable>
#include <future>
#include <string_view>
#include <thread>
#include <fstream>
#include <iostream>
#include <limits>
#include <set>
#include <sstream>
#include <z3++.h>

namespace stdgen::n7 {
namespace {
using Clock=std::chrono::steady_clock;
int row_y(int r,int local) {return r*height+(r%2 ? height-local:local);}

// M1 on a shared tree can return to the same axis through another
// metal. A sub-rule end gap between its own two disconnected stripes
// cannot be solved by changing the via enclosures alone. Fill only
// between consecutive sites of one tree, retaining every via and pin.
bool join_m1_tips(std::vector<NetRoute>& routes) {
    std::map<int,std::map<int,size_t>> axes;
    for (size_t i=0;i<routes.size();++i) for (const auto& [a,b]:routes[i].edges)
        for (auto p:{a,b}) if (p.z==3) {
            auto [it,fresh]=axes[p.col].emplace(p.y/18,i);
            if (!fresh && it->second!=i) return false;
        }
    bool joined=false;
    for (const auto& [col,tips]:axes) {
        auto lower=tips.begin();
        for (auto upper=std::next(lower);upper!=tips.end();lower=upper++) {
            if (lower->second!=upper->second) continue;
            const int gap=y(upper->first)-y(lower->first)-200;
            if (gap<=0 || gap>=240) continue;
            auto& net=routes[upper->second];
            auto& bridge=net.paths.emplace_back();
            for (int t=lower->first;t<=upper->first;++t) {
                Point point{col*(pitch/4),18*t,3,col};
                if (!bridge.empty()) net.edges.emplace_back(bridge.back(),point);
                bridge.push_back(point);
            }
            joined=true;
        }
    }
    return joined;
}

RouteEffort screen_effort(const Placement& p,const Config& cfg) {
    // SAT retries can extend PODE after the planned-contact variant is screened.
    const bool full_screen_variant=p.plan_contacts && (cfg.sat_fallback || p.extend_pode);
    if (cfg.rows>=2 && p.packed_rows && !cfg.negotiated_routing && !full_screen_variant)
        return RouteEffort::Explore;
    return RouteEffort::Screen;
}

// Charge only Deep routing time to the placement search's escalation budget.
class DeepRouteBudget {
    const unsigned workers;
    const size_t max_trials;
    std::set<placement::LayoutKey> placements;
    Clock::duration remaining;
public:
    explicit DeepRouteBudget(int seconds,unsigned layout_workers=1)
        :workers(std::clamp(layout_workers,1u,std::max(1u,std::thread::hardware_concurrency()))),
         max_trials(size_t(12)*workers) {
        const auto all_trials=std::chrono::duration_cast<std::chrono::milliseconds>(12*route_budget(RouteEffort::Deep).wall);
        const auto per_worker=seconds ? std::min(all_trials,std::chrono::milliseconds(400LL*seconds)) : all_trials;
        remaining=per_worker*workers;
    }
    std::optional<Clock::time_point> begin(const Placement& p,int missing,bool access_failed,
                                          Clock::time_point now,Clock::time_point deadline) {
        if (placements.size()>=max_trials || remaining<=Clock::duration::zero() || now>=deadline ||
            !(missing==1 || missing==2 || (missing==0 && access_failed))) return {};
        if (!placements.insert(placement::layout_key(p)).second) return {};
        // The ledger is charged in worker time. Give parallel near misses
        // independent slices; a single reservation used to hide the remaining
        // allowance from the other workers in the same width batch.
        auto slice=remaining;
        if (workers>1) slice/=max_trials+1-placements.size();
        return std::min({deadline,now+slice,now+route_budget(RouteEffort::Deep).wall});
    }
    void charge(Clock::duration elapsed) {remaining-=elapsed;}
};

#ifndef MGEN_TEST_DRAW_DEVICES
void write_candidate(const std::string& path,const Cell& cell,const Placement& p,const RowGeometry& geometry) {
    std::ofstream devices(path+".device-rows");
    devices.exceptions(std::ios::failbit|std::ios::badbit);
    for (auto band:{&p.p,&p.n}) for (const auto& dev:*band)
        devices<<dev.fet.name<<" "<<dev.row<<"\n";
    devices.close();
    write_rows(path+".gds2",cell,geometry);
    if (std::getenv("STDGEN_NATIVE_READBACK")) {
        std::ofstream trace(path+".native-geometry");
        trace.exceptions(std::ios::badbit|std::ios::failbit);
        for (const auto& b:geometry.boxes) trace<<"B "<<b.layer<<" "<<b.mask<<" "<<b.left<<" "<<b.bottom<<" "<<b.right<<" "<<b.top<<"\n";
        for (const auto& l:geometry.labels) trace<<"T "<<l.layer<<" "<<l.type<<" "<<l.x<<" "<<l.y<<" "<<l.name<<"\n";
        for (auto band:{&p.n,&p.p}) for (const auto& d:*band)
            trace<<"G "<<x(d.x+1)<<" "<<row_coordinate(d.row,d.fet.pmos?378:102)<<" "<<d.fet.gate<<"\n";
        trace.close();
    }
}

unsigned worker_count(const char* name,unsigned fallback,unsigned minimum) {
    const char* value=std::getenv(name);
    if (!value) return fallback;
    std::string_view token(value);
    unsigned count=0;
    auto [end,error]=std::from_chars(value,value+token.size(),count);
    if (error!=std::errc{} || end!=value+token.size() || count<minimum)
        throw std::invalid_argument(std::string(name)+(minimum ? " must be a positive integer" : " must be a non-negative integer"));
    return count;
}

class AsyncSatPool {
    std::function<void()> abort;
    std::vector<std::thread> threads;
public:
    explicit AsyncSatPool(std::function<void()> stop):abort(std::move(stop)) {}
    template<class Worker>
    void start(unsigned count,Worker worker) {
        for (unsigned i=0;i<count;++i) threads.emplace_back(worker);
    }
    void join() {
        for (auto& t:threads) t.join();
        threads.clear();
    }
    ~AsyncSatPool() {
        abort();
        join();
    }
};

// Give the whole-cell router two access sites on either side of the devices.
void reserve_access_sites(Placement& p,int rows) {
    if (rows<3) return;
    for (auto band:{&p.n,&p.p})
        for (auto& d:*band) d.x+=4;
    p.width+=8;
}

std::vector<int> row_offsets(const Placement& p,int r,std::string& failure) {
    auto row=row_view(p,r);
    int lo=p.width,hi=0;
    for (auto band:{&row.n,&row.p}) for (const auto& d:*band) {
        lo=std::min(lo,d.x);hi=std::max(hi,d.x+2);
    }
    std::vector<int> offsets;
    const int first=p.packed_rows ? 0:-lo, last=p.packed_rows ? 0:p.width-hi;
    for (int shift=first;shift<=last;shift+=2) {
        auto test=row;
        RowGeometry g;
        for (auto band:{&test.n,&test.p})
            for (auto& d:*band) d.x+=shift;
        draw(g,test,{});
        if (budget_od(g,test,failure)) offsets.push_back(shift);
    }
    return offsets;
}

// Fixed FEOL replay never imports contacts or routes. Check every MOS against
// the CDL and reject poly components that cut a device or short unlike gates.
Placement read_fixed_devices(const Cell& cell,const Config& cfg) {
    if (!cfg.fixed_width_nm) throw std::runtime_error("fixed devices require a fixed width");
    Placement p{};p.width=2*(cfg.fixed_width_nm/57-2);
    p.extend_pode=cfg.fixed_cpo.empty();
    std::map<std::string,Fet> remaining;
    for (const auto& f:cell.devices) remaining.emplace(f.name,f);
    std::set<std::tuple<int,int,bool>> used;
    std::ifstream input(cfg.fixed_devices);
    if (!input) throw std::runtime_error("cannot open fixed devices");
    std::string line;
    while (std::getline(input,line)) {
        std::istringstream in(line);std::string name,left,gate,right,extra;int row,col;
        if (!(in>>name>>row>>col>>left>>gate>>right) || (in>>extra) || !remaining.count(name))
            throw std::runtime_error("invalid fixed device: "+line);
        auto f=remaining.at(name);remaining.erase(name);
        bool flip=f.source==left;
        if (row<0 || row>=cfg.rows || col<0 || col%2 || col+2>p.width || f.gate!=gate ||
            (flip?f.source:f.drain)!=left || (flip?f.drain:f.source)!=right ||
            !used.emplace(row,col,f.pmos).second) throw std::runtime_error("invalid fixed topology at "+name);
        (f.pmos?p.p:p.n).push_back({f,col,flip,row});
    }
    if (!remaining.empty()) throw std::runtime_error("fixed placement misses devices");
    if (!cfg.fixed_cpo.empty()) {
        std::ifstream mask(cfg.fixed_cpo);
        if (!mask) throw std::runtime_error("cannot open fixed CPO");
        while (std::getline(mask,line)) {
            std::istringstream in(line);std::array<int,4> b;std::string extra;
            if (!(in>>b[0]>>b[1]>>b[2]>>b[3]) || in>>extra ||
                b[0]<0 || b[2]>width(p) || b[2]-b[0]<114 || b[0]%57 || b[2]%57 ||
                b[3]-b[1]!=32 || b[1]<-16 || b[3]>cfg.rows*height+16)
                throw std::runtime_error("invalid fixed CPO: "+line);
            p.fixed_cpo.push_back(b);
        }
        for (int y:{0,cfg.rows*height})
            if (std::find(p.fixed_cpo.begin(),p.fixed_cpo.end(),std::array<int,4>{0,y-16,width(p),y+16})==p.fixed_cpo.end())
                throw std::runtime_error("missing external CPO");
        RowGeometry g;
        for (int cx=57;cx<width(p);cx+=pitch) g.box(17,0,cx-8,0,cx+8,cfg.rows*height);
        for (auto b:p.fixed_cpo) g.box(17,11,b[0],b[1],b[2],b[3]);
        std::map<std::tuple<int,int,int>,std::string> owners;
        for (auto band:{&p.n,&p.p}) for (const auto& d:*band) {
            int cx=x(d.x+1),cy=row_coordinate(d.row,d.fet.pmos?378:102);
            auto spans=conducting_spans(g,17,cx);
            auto span=std::find_if(spans.begin(),spans.end(),[&](auto s){return s.first<=cy-38 && cy+38<=s.second;});
            if (span==spans.end()) throw std::runtime_error("CPO cuts device "+d.fet.name);
            auto [it,added]=owners.emplace(std::make_tuple(cx,span->first,span->second),d.fet.gate);
            if (!added && it->second!=d.fet.gate) throw std::runtime_error("CPO shorts unlike gates");
        }
    }
    return p;
}

#endif

// A square signal contact on either MD or MP can use VD or VG. Resolve
// the two via families and their two masks on the actual selected landings.
bool color_signal_contacts(const GateContext& ctx,GateSites sites,Placement& row,bool timed) {
    std::sort(sites.begin(),sites.end());
    z3::context z;
    z3::solver solver(z);
    std::vector<z3::expr> colors;
    std::vector<GateVia> shapes;
    auto add=[&](GateVia shape,bool fixed_vg) {
        auto color=z.bv_const(("family_mask_"+std::to_string(colors.size())).c_str(),2);
        if (fixed_vg) solver.add(color.extract(1,1)==0);
        for (size_t i=0;i<shapes.size();++i)
            if (vg_edge(shape,shapes[i])) solver.add(color!=colors[i]);
        colors.push_back(color);shapes.push_back(shape);
    };
    for (auto [col,t]:sites) add({x(col),y(t),16,16},false);
    for (auto rail:ctx.rails) add(rail,true);
    auto deadline=timed ? Clock::now()+std::chrono::milliseconds(500) : Clock::time_point::max();
    while (Clock::now()<deadline) {
        auto left=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-Clock::now()).count();
        if (timed) solver.set("timeout",unsigned(std::max<int64_t>(1,left)));
        if (solver.check()!=z3::sat) return false;
        auto model=solver.get_model();
        GateSites vg,md_vg;
        std::vector<int> gate_vd;
        std::vector<GateVia> vd;
        for (size_t i=0;i<sites.size();++i) {
            auto [col,t]=sites[i];
            if (model.eval(colors[i],true).get_numeral_uint()<2) {
                vg.push_back(sites[i]);
                if (!(col%2)) md_vg.push_back(sites[i]);
            } else {
                vd.push_back(shapes[i]);
                if (col%2) gate_vd.push_back(col);
            }
        }
        if (ctx.valid(vg) && vg_bipartite(vd)) {
            row.gate_vd_columns=std::move(gate_vd);
            row.diffusion_vg_sites=std::move(md_vg);
            return true;
        }
        // With fixed rails, an uncolorable VG subset remains uncolorable
        // when more signal VG contacts are added. Block that subset only.
        for (size_t i=vg.size();i>0;--i) {
            auto sub=vg;sub.erase(sub.begin()+i-1);
            if (!ctx.valid(sub)) vg=std::move(sub);
        }
        if (vg.empty()) return false;
        z3::expr_vector change(z);
        for (auto site:vg) {
            size_t i=std::lower_bound(sites.begin(),sites.end(),site)-sites.begin();
            change.push_back(colors[i].extract(1,1)!=0);
        }
        solver.add(z3::mk_or(change));
    }
    return false;
}

bool draw_devices(RowGeometry& geometry,const Placement& p,const Config& cfg,const std::vector<NetRoute>& routes,const std::vector<CutPlan>* solved=nullptr) {
    auto reject=[](const std::string& check,int row=-1) {
        search_log("draw_devices ",row>=0 ? "row="+std::to_string(row)+" " : "", "failed=",check);
        return false;
    };
    int w=width(p);
    const auto windows=gate_windows(p,cfg.rows);
    geometry.box(108,0,0,0,w,cfg.rows*height);
    for (int r=0;r<cfg.rows;++r) {
        auto row=row_view(p,r);
        auto nets=device_access(routes,r);
        std::vector<const NetRoute*> owners;
        GateSites md;
        std::vector<GateVia> holes;
        for (const auto& n:nets) {
            owners.push_back(&n);
            for (auto pt:n.terminals) if (!(pt.col%2)) {
                md.emplace_back(pt.col,pt.y/18);
                holes.push_back({x(pt.col),y(pt.y/18),16,16});
            }
        }
        std::vector<CutSite> witness;
        const auto cuts=solved ? solved->at(r) : native_cuts(owners,w,&witness);
        if (cuts.violations) {
            for (auto s:witness) search_log("row-cut conflict row=",r," net=",owners.at(s.owner)->name,
                                            " track=",s.track," col=",s.col," via=",s.via);
            return reject("cuts",r);
        }
        if (!contacts_clear(row,nets)) return reject("contacts_clear",r);
        if (row.plan_contacts && contact_window(owners,last_column(row),row.md_bridge).conflicts)
            return reject("contact_window",r);
        auto gates=routed_gates(nets);
        GateContext context(row);
        auto families=assign_gates(context,gates,holes);
        if (families.valid) row.gate_vd_columns=std::move(families.vd);
        else if (!try_md_family(context,gates,md,row)) {
            gates.insert(gates.end(),md.begin(),md.end());
            if (!color_signal_contacts(context,gates,row,cfg.seconds!=0)) return reject("contact_coloring",r);
        }
        RowGeometry local;
        draw(local,row,nets,&cuts);
        std::string failure;
        if (!budget_od(local,row,failure)) return reject("budget_od "+failure,r);
        append_device_row(geometry,local,r,windows,p.fixed_cpo);
        for (auto l:local.labels) {
            if (r && row_y(r,l.y)==r*height) continue;
            geometry.text(l.layer,l.name,l.x,row_y(r,l.y),l.type);
        }
    }
    if (!signal_bridges_ok(geometry,p,cfg.rows)) return reject("signal_bridges");
    if (!md_bridges_ok(geometry,p,windows)) return reject("md_bridges");
    if (!gate_domains_ok(geometry,p,routes)) return reject("gate_domains");
    if (!terminal_geometry_ok(geometry,routes)) return reject("terminal_geometry");
    return true;
}
void draw_routing(RowGeometry& g,const Placement& p,const Config& cfg,const std::vector<NetRoute>& routes) {
    int w=width(p),h=cfg.rows*height;
    for (const auto& n:routes) {
        for (auto b:routed_metals(n,w,h)) {
            g.boxes.push_back(b);
            if (b.layer==51) g.box(51,250,b.left,b.bottom,b.right,b.top);
        }
        if (n.pin.z==3) g.text(202,n.name,x(n.pin.col),y(n.pin.y/18),31);
    }
}
}
namespace {
// Audit the final physical rectangles, after any access legalization.
bool separate_rails_ok(const RowGeometry& g,const Placement& placement,int rows,std::string& failure) {
    int w=width(placement);
    for (int i=0;i<=rows;++i) {
        int cy=i*height,mask=255+i%2;
        int other_mask=i%2 ? 255 : 256;
        const std::string net=i%2?"VDD":"VSS";
        bool full=false;
        for (const auto& b:g.boxes) {
            if (b.bottom>=cy+60 || b.top<=cy-60 || b.right<=0 || b.left>=w) continue;
            if (b.layer==180 && b.mask==mask && b.left==0 && b.right==w &&
                b.bottom==cy-60 && b.top==cy+60) full=true;
            if ((b.layer==180 && (b.mask==109+i%2 || b.mask==other_mask)) || b.layer==159) {
                failure="cut, opposite mask or VIA0 on "+net+" rail "+std::to_string(i);
                return false;
            }
        }
        int labels=0;
        for (const auto& t:g.labels) if (t.layer==202 && t.type==180 && t.y==cy && t.x>=0 && t.x<=w) {
            if (t.name!=net) {failure="wrong label on rail "+std::to_string(i);return false;}
            ++labels;
        }
        if (!full || labels!=1) {failure="missing/ambiguous rail "+std::to_string(i);return false;}
    }
    for (const auto& b:g.boxes) if (b.layer==159 && (b.bottom<100 || b.top>rows*height-100)) {
        failure="VIA0 violates 50 nm exterior setback";return false;
    }
    for (int r=0;r<rows;++r) {
        const auto row=row_view(placement,r);
        for (bool high:{false,true}) {
            const auto& band=high?row.p:row.n;
            std::set<int> shared;
            for (int gate:RailGateRuns(band).straps) shared.insert(gate+1);
            for (const auto& [col,name]:stripe(band)) {
                if (col%2 || shared.count(col) || name!=(high?"VDD":"VSS")) continue;
                int cx=x(col),cy=row_y(r,high?446:34);
                bool contact=false,extension=false;
                for (const auto& b:g.boxes) if (b.layer==179 && b.left<cx && b.right>cx && b.bottom<cy && b.top>cy) {
                    contact|=b.mask==270;extension|=b.mask==274;
                }
                if (!contact || !extension) {failure="missing "+name+" device contact row="+
                    std::to_string(r)+" x_nm="+std::to_string(cx/2);return false;}
            }
        }
    }
    return true;
}
// A legal site footprint can still merge into an illegal final length.
bool legal_m1_stripes(const RowGeometry& g) {
    std::map<std::tuple<int,int,int>,std::vector<std::pair<int,int>>> stripes;
    for (auto b:g.boxes) if (b.layer==31)
        stripes[{b.mask,b.left,b.right}].emplace_back(b.bottom,b.top);
    for (auto& [axis,segments]:stripes) {
        std::sort(segments.begin(),segments.end());
        auto [lo,hi]=segments.front();
        for (auto [a,b]:segments) {
            if (a>hi) {
                if (!legal_m1_length(hi-lo)) return false;
                lo=a;
            }
            hi=std::max(hi,b);
        }
        if (!legal_m1_length(hi-lo)) return false;
    }
    return true;
}
}

#ifndef MGEN_TEST_DRAW_DEVICES
void generate_native_rows(const Cell& cell,const Config& cfg) {
    if (cfg.rows>(std::numeric_limits<int>::max()-height)/height)
        throw std::runtime_error("requested routing grid exceeds supported cell size");
    SearchCheckpoint checkpoint(cell,cfg);
    const auto start=Clock::now();
    PlacementFeedback feedback{cfg.deadline,{}};
    auto& deadline=feedback.deadline;
    const unsigned cores=std::thread::hardware_concurrency();
    const auto layout_workers=worker_count("STDGEN_LAYOUT_WORKERS",
        cfg.emit_route_alternatives || !cfg.fixed_devices.empty() || cfg.negotiated_routing ?
        1u : std::clamp(cores/4u,1u,8u),1);
    const auto async_sat_workers=worker_count("STDGEN_ASYNC_SAT_WORKERS",
        cfg.sat_fallback && !cfg.emit_route_alternatives && cfg.fixed_devices.empty() && cores>=4 ? 2u : 0u,0);
    std::mutex state_mu,accept_mu;
    std::condition_variable sat_cv;
    std::atomic<bool> found{false},cancel_flag{false};
    bool placement_done=false;
    std::atomic<bool> abort_sat{false};
    std::exception_ptr worker_error;
    std::optional<Placement> winner;
    placement::RoutedCost winner_cost;
    // Read the winner's layer use between batches, after all workers join.
    bool upper_wiring=false;
    auto stop_search=[&] {
        return (cancel_flag.load(std::memory_order_acquire) && !cfg.emit_route_alternatives) ||
               abort_sat.load(std::memory_order_relaxed);
    };
    auto stop_workers=[&](std::exception_ptr error={}) {
        {
            std::lock_guard lock(state_mu);
            if (error && !worker_error) worker_error=error;
            abort_sat=true;
            cancel_flag.store(true);
        }
        sat_cv.notify_all();
    };
    auto winning_placement=[&] {
        std::lock_guard lock(accept_mu);
        return winner;
    };
    auto search_deadline=[&] {
        std::lock_guard lock(state_mu);
        return deadline;
    };
    int window_remaining=cfg.sat_top_k;
    Clock::duration sat_time{},window_time{},route_time{},evaluation_time{},placement_time{};
    // Placement time is main-thread wall time. Worker phase times are cumulative.
    struct Timer {
        Clock::duration& total;
        std::mutex& mu;
        Clock::time_point start=Clock::now();
        ~Timer(){std::lock_guard lock(mu);total+=Clock::now()-start;}
    };
    search_log("cell-budget seconds=",cfg.seconds," rows=",cfg.rows,
               " router=",cfg.negotiated_routing ? "pathfinder" : "population",
               " layout_workers=",layout_workers," async_sat_workers=",async_sat_workers);
    const std::string prefix=cfg.output.string()+cell.name;
    std::set<placement::LayoutKey> seen;
    unsigned seed=1;
    if (auto env=std::getenv("STDGEN_SEED")) seed=std::stoul(env);
    unsigned trials=0;
    DeepRouteBudget deep_budget(cfg.seconds,cfg.sat_fallback ? 1 : layout_workers);
    const auto* layout_cancel=cfg.emit_route_alternatives ? &abort_sat : &cancel_flag;
    auto accept=[&](const Placement& p,const std::vector<NetRoute>& routes,const std::vector<CutPlan>* whole_cell_cuts,
                    const std::vector<CutPlan>* local_window_cuts,const std::string& id,unsigned route_seed,int cross,const std::set<int>& occupied,bool wrote,bool* access_failed=nullptr) {
        int cell_width=width(p);
        RowGeometry g;
        const auto* cuts=whole_cell_cuts ? whole_cell_cuts : local_window_cuts;
        if (cfg.gate_tap_rows && !gate_taps_connected(cell,p,cfg,routes)) {
            search_log("route rejected by gate tap connectivity");
            return wrote;
        }
        if (!draw_devices(g,p,cfg,routes,cuts)) {
            search_log("route rejected by row contact/cut legalization");
            return wrote;
        }
        for (const auto& e:cpo_endpoints(g,p)) if (e.violated()) {
            std::ostringstream line;
            line<<"route rejected CPO.R.7 axis_nm="<<e.axis/2.0<<" cut_y_nm="<<e.cut_y/2.0;
            for (int side:{0,1}) for (const auto& b:e.mp[side])
                line<<" mp_box_dbu="<<b.left<<','<<b.bottom<<','<<b.right<<','<<b.top;
            search_log(line.str());
            return wrote;
        }
        draw_routing(g,p,cfg,routes);
        // Verify each modelled transistor on its physical row. Dummy OD
        // and the overall height cannot satisfy the occupancy check.
        std::set<int> printed;
        auto contains=[](const Rectangle& b,int x,int y) {
            return b.left<x && x<b.right && b.bottom<y && y<b.top;
        };
        for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band) {
            int gx=x(d.x+1),gy=row_y(d.row,d.fet.pmos?378:102);
            bool od=false,po=false,pode=false;
            for (auto b:g.boxes) if (contains(b,gx,gy)) {
                od|=b.layer==6 && b.mask==0;
                po|=b.layer==17 && b.mask==0;
                pode|=b.layer==206 && b.mask==28;
            }
            if (!od || !po || pode) throw std::logic_error("missing functional gate on assigned row");
            printed.insert(d.row);
        }
        if (printed!=occupied) throw std::logic_error("row occupancy lost before GDS output");
        auto archive=[&](const RowGeometry& original,const std::string& id,
                         const std::vector<NetRoute>* amended=nullptr) {
            RowGeometry aligned;
            if (cfg.max_metal_layer>=3) {
                aligned=original;
                align_vertical_masks(aligned);
            }
            const auto& geometry=cfg.max_metal_layer>=3 ? aligned:original;
            std::string failure;
            if (!separate_rails_ok(geometry,p,cfg.rows,failure)) {
                search_log("power rejected ",id," ",failure); return;
            }
            if (!pin_windows(geometry,cell,cell_width,cfg.rows,failure)) {
                if (access_failed) *access_failed=true;
                search_log("access rejected ",id," ",failure);
                return;
            }
            if (!legal_m1_stripes(geometry)) {
                search_log("metal rejected ",id," predicate=merged_m1_length");
                return;
            }
            if (!native_metal_edges_ok(geometry,cell_width,cfg.rows,&failure)) {
                search_log("metal rejected ",id," predicate=",failure);
                return;
            }
            int top=0;
            const auto span=wiring_span(geometry);
            std::set<std::tuple<int,int,int>> vias;
            for (auto b:geometry.boxes) {
                if (b.layer>=31 && b.layer<=35) top=std::max(top,b.layer-30);
                if ((b.layer>=51 && b.layer<=54) || b.layer==159)
                    vias.emplace(b.layer,(b.left+b.right)/2,(b.bottom+b.top)/2);
            }
            if (top>cfg.max_metal_layer) throw std::logic_error("routed metal exceeds configured cap");
            std::unique_lock publish(accept_mu);
            // Workers that already completed all checks may still improve
            // a simultaneous publication. Never let a late retry displace
            // a better geometry or overwrite the primary on cancellation.
            const placement::RoutedCost cost{1LL*cfg.rows*(cell_width/pitch),span.cost(),vias.size()};
            const bool primary=!winner || (!cfg.emit_route_alternatives && cost<winner_cost);
            if (abort_sat.load() || (!primary && !cfg.emit_route_alternatives)) return;
            if (primary) {
                write_candidate(prefix,cell,p,geometry);
                search_log("layout-best previous_cpp=",winner ? width(*winner)/pitch:0,
                           " printed_cpp=",cell_width/pitch," row_cpp=",1LL*cfg.rows*(cell_width/pitch),
                           " vias=",vias.size()," candidate=",id,
                           " m1_nm=",span.m1/2.0," upper_nm=",span.upper/2.0,
                           " elapsed_ms=",std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-start).count());
            }
            if (cfg.emit_route_alternatives) write_candidate(prefix+"."+id,cell,p,geometry);
            std::ofstream report(prefix+".candidates",primary?std::ios::trunc:std::ios::app);
            report.exceptions(std::ios::badbit|std::ios::failbit);
            if (primary) report<<cell_width/pitch<<" primary "<<top<<" "<<vias.size()<<" "<<occupied.size()<<" "<<cross<<"\n";
            report<<cell_width/pitch<<" "<<id<<" "<<top<<" "<<vias.size()<<" "<<occupied.size()<<" "<<cross<<"\n";
            report.close();
            if (primary) {
                winner=p;
                winner_cost=cost;
                upper_wiring=top>=2;
                if (!cfg.sat_fallback && !cfg.negotiated_routing && !cfg.emit_route_alternatives)
                    winner->route_seeds=std::make_shared<const std::vector<NetRoute>>(amended ? *amended:routes);
            }
            {
                std::lock_guard lock(state_mu);
                cancel_flag.store(true);
                found.store(true,std::memory_order_release);
            }
            publish.unlock();
            sat_cv.notify_all();
            wrote=true;
            search_log("access accepted ",id,failure);
        };
        // Whole-cell SAT supplies complete pin access. A window retains raw
        // population pins on its frozen trees, together with the solved cuts.
        if (whole_cell_cuts) {archive(g,id);return wrote;}
        auto direct=shape_pin_stems(g,cell_width,cfg.rows);
        archive(direct,id+"-stem");
        if (stop_search()) return wrote;
        if (!wrote) {
            if (auto packed=pack_column_stems(direct,cell_width,cfg.rows))
                archive(*packed,id+"-column");
            if (stop_search()) return wrote;
        }
        if (!wrote && !cuts) {
            auto amended=routes;
            if (join_m1_tips(amended)) {
                RowGeometry joined;
                if (draw_devices(joined,p,cfg,amended)) {
                    bool legal=true;
                    for (const auto& end:cpo_endpoints(joined,p)) legal &= !end.violated();
                    if (legal) {
                        draw_routing(joined,p,cfg,amended);
                        auto shaped=shape_pin_stems(joined,cell_width,cfg.rows);
                        archive(shaped,id+"-joined",&amended);
                        if (!wrote) if (auto packed=pack_column_stems(shaped,cell_width,cfg.rows))
                            archive(*packed,id+"-joined-column",&amended);
                    }
                }
            }
            if (stop_search()) return wrote;
        }
        const auto until=search_deadline();
        std::string access_reason;
        auto access=legalize_row_access(g,cell_width,cfg.rows,
                cfg.seconds ? std::min(until,Clock::now()+std::chrono::seconds(3)) : until,route_seed,&access_reason);
        if (access) archive(*access,id+"-access");
        if (!access) {
            if (access_failed) *access_failed=true;
            search_log("access rejected ",id," predicate=",access_reason);
        }
        return wrote;
    };
    auto try_deep=[&](const Placement& p,unsigned trial,unsigned variant,int missing,bool access_failed,
                      int cross,const std::set<int>& occupied,std::shared_ptr<const RowRouteInputs> inputs,
                      placement::RouteConflict* conflict=nullptr,
                      std::vector<NetRoute>* partial=nullptr,const std::vector<NetRoute>* prior=nullptr) {
        if (cfg.negotiated_routing || stop_search()) return false;
        const auto begin=Clock::now();
        std::optional<Clock::time_point> until;
        {
            std::lock_guard lock(state_mu);
            until=deep_budget.begin(p,missing,access_failed,begin,deadline);
            // A multi-row assembly has already routed its local subproblems.
            // Avoid spending an entire generation budget on one seam while
            // other complete forests wait for their first physical check.
            if (until && p.route_seeds && cfg.rows>=4 && prior)
                until=std::min(*until,begin+std::chrono::seconds(15));
            // Reserve the allowance so overlapping Deep calls cannot spend it twice.
            if (until) deep_budget.charge(*until-begin);
        }
        if (!until) return false;
        auto deep=route_whole(cell,p,cfg,seed+variant,*until,nullptr,nullptr,nullptr,
                              std::move(inputs),nullptr,RouteEffort::Deep,layout_cancel,conflict,prior);
        auto spent=Clock::now()-begin;
        if (cfg.snapshots && !deep.empty())
            cfg.snapshots->observe(cell,cfg,p,"deep",trial,variant,seed+variant,deep,conflict,prior);
        {
            std::lock_guard lock(state_mu);
            deep_budget.charge(spent-(*until-begin));
            route_time+=spent;
        }
        double seconds=std::chrono::duration<double>(spent).count();
        auto disconnected=std::count_if(deep.begin(),deep.end(),[](const auto& n){return !n.connected;});
        std::string missing_names;
        for (const auto& net:deep) if (!net.connected) missing_names+=net.name+",";
        search_log("deep-route trial=",trial," variant=",variant," prior_missing=",missing," seconds=",seconds,
                   " jobs=",deep.size()," disconnected=",disconnected," missing=",missing_names);
        if (disconnected && partial) {
            *partial=std::move(deep);
            return false;
        }
        return !deep.empty() && !disconnected &&
               accept(p,deep,nullptr,nullptr,"deep-"+std::to_string(trial)+"-"+std::to_string(variant),
                      seed+variant,cross,occupied,false);
    };
    struct Retry {
        Placement p;std::string key;
        std::tuple<int,int,int,int> score;
        unsigned trial,variant;int cross;std::set<int> occupied;
    };
    std::vector<Retry> shortlist;
    std::set<std::string> tried;
    // A slot is leased only around a live population route. The cut plans stay
    // with that route until its geometry has been checked.
    auto screen_route=[&](const Placement& p,unsigned variant,bool* exhausted,
                          std::shared_ptr<const RowRouteInputs> inputs,WindowBudget& local_window,
                          const std::atomic<bool>* cancel,placement::RouteConflict* conflict=nullptr) {
        {
            std::lock_guard lock(state_mu);
            if (window_remaining>0) {
                --window_remaining;
                local_window.remaining=1;
            }
        }
        const auto before=Clock::now();
        auto until=local_window.deadline;
        const auto effort=screen_effort(p,cfg);
        if (cfg.seconds) until=std::min(until,before+route_budget(effort).wall);
        if (cfg.seconds && !cfg.negotiated_routing && !cfg.sat_fallback && !cfg.fixed_width_nm &&
            cfg.fixed_devices.empty() && !p.route_seeds && inputs) {
            const auto limit=std::min(until,before+std::chrono::milliseconds(60));
            if (auto slice=contention_budget(p,cfg,*inputs,limit,cancel))
                until=std::min(until,before+*slice);
        }
        auto routes=route_whole(cell,p,cfg,seed+variant,until,nullptr,exhausted,nullptr,
                                std::move(inputs),&local_window,effort,cancel,conflict,p.route_seeds.get());
        if (p.route_seeds && conflict)
            search_log("tile-reuse donors=",p.route_seeds->size()," inherited=",conflict->inherited,
                       " jobs=",routes.size()," disconnected=",conflict->missing);
        std::lock_guard lock(state_mu);
        window_remaining+=local_window.remaining;
        window_time+=local_window.elapsed;
        route_time+=Clock::now()-before-local_window.elapsed;
        return routes;
    };
    const auto enabled=[](const char* key) {
        const auto* value=std::getenv(key);
        return value && std::string_view(value)=="1";
    };
    const bool replay=enabled("STDGEN_FEEDBACK_REPLAY"),side_step=enabled("STDGEN_FEEDBACK_SIDE_STEP");
    auto repair_layout=[&](Placement& parent,placement::RouteConflict& conflict,std::vector<NetRoute>& forest,unsigned trial,unsigned variant,
                           int& cross,const std::set<int>& occupied) {
        const auto end=std::min(deadline,Clock::now()+std::chrono::milliseconds(800));
        struct Detour {
            Placement p;
            placement::RouteConflict conflict;
            std::vector<NetRoute> forest;
        };
        std::optional<Detour> detour;
        for (int step=0;step<2 && !stop_search() && Clock::now()<end;++step) {
            const auto& origin=detour ? detour->p:parent;
            const auto& witness=detour ? detour->conflict:conflict;
            const auto& prior=detour ? detour->forest:forest;
            if (std::getenv("STDGEN_TRACE_ROUTE_FEEDBACK")) placement::trace_conflict(witness,trial);
            auto options=feedback.repair_candidates(cell,cfg,origin,witness,prior,end);
            if (replay) placement::rank_repairs(cell,cfg,options,prior,end,layout_cancel,trial);
            bool improved=false;
            size_t slots=0;
            for (size_t i=0;i<options.size() && slots<6 && !stop_search() && Clock::now()<end;++i) {
                auto& [p,inputs,score]=options[i];
                std::string evidence;
                if (gate_landing_failure(*inputs,evidence)) {
                    search_log("gate assignment rejected trial=",trial," variant=",variant," option=",i," ",evidence);
                    continue;
                }
                if (auto row=compulsory_cut_failure(*inputs,evidence)) {
                    search_log("local preflight rejected trial=",trial," variant=",variant," option=",i,
                               " width_cpp=",width(p)/pitch," row=",*row," compulsory_sites=",evidence);
                    continue;
                }
                ++slots;
                placement::RouteConflict next;
                const auto before=Clock::now();
                auto nets=route_whole(cell,p,cfg,seed+variant,std::min(end,before+std::chrono::milliseconds(180)),
                                      nullptr,nullptr,nullptr,inputs,nullptr,RouteEffort::Local,layout_cancel,&next,&prior);
                {
                    std::lock_guard lock(state_mu);
                    route_time+=Clock::now()-before;
                }
                if (stop_search() || nets.empty()) break;
                if (cfg.snapshots)
                    cfg.snapshots->observe(cell,cfg,p,"feedback",trial,variant,seed+variant,nets,&next,&prior,{},step,int(i));
                const bool contact_only=p.md_bridge!=origin.md_bridge || p.signal_bridge_row!=origin.signal_bridge_row;
                if (!next.missing || next.missing<conflict.missing)
                    cross=placement::signal_counts(p).crossings;
                bool solved=!next.missing && accept(p,nets,nullptr,nullptr,"feedback-"+std::to_string(trial)+"-"+
                                    std::to_string(step)+"-"+std::to_string(i),seed+variant,cross,occupied,false);
                std::string missing_names;
                for (const auto& net:nets) if (!net.connected) missing_names+=net.name+",";
                search_log("feedback-route trial=",trial," variant=",variant," step=",step," option=",i,
                           " width_cpp=",width(p)/pitch," source=",p.route_seeds ? "tiles" : p.from_row_trails ? "trails" : "blocks",
                           " contact_only=",contact_only," prior_missing=",witness.missing," prior_jobs=",prior.size(),
                           " demand_score=",score.first," unbound_est=",score.second," inherited=",next.inherited,
                           " jobs=",nets.size()," disconnected=",next.missing," missing=",missing_names," accepted=",solved,
                           " seconds=",std::chrono::duration<double>(Clock::now()-before).count()," detour=",bool(detour));
                if (solved) return true;
                // The second step may explore a newly opened terminal on
                // the same nets. Only a strict improvement replaces the
                // original forest used for Deep if the detour fails.
                if (side_step && !step && prior.size()==nets.size() &&
                    placement::fewer_sealed_groups(witness,next)) {
                    search_log("feedback-side-step trial=",trial," variant=",variant," option=",i);
                    detour.emplace(Detour{std::move(p),std::move(next),std::move(nets)});
                    break;
                }
                if (next.missing && next.missing<conflict.missing) {
                    forest=std::move(nets);
                    parent=std::move(p);
                    conflict=std::move(next);
                    improved=true;
                    break;
                }
            }
            if (!improved && !detour) break;
        }
        return false;
    };
    struct RepairSeed {
        Placement p;
        placement::RouteConflict conflict;
        std::vector<NetRoute> forest;
        unsigned trial,variant;
        int cross;
        std::set<int> occupied;
    };
    using ConflictKey=std::vector<std::tuple<std::string,int,int,int,bool>>;
    std::set<ConflictKey> escalated;
    auto conflict_key=[](const RepairSeed& seed) {
        ConflictKey key;
        for (const auto& s:seed.conflict.sites) key.emplace_back(s.net,s.col,s.track,s.layer,s.sealed);
        std::sort(key.begin(),key.end());
        return key;
    };
    const bool diversify=enabled("STDGEN_DIVERSE_REPAIR");
    auto repair=[&](RepairSeed candidate) {
        Timer evaluate{evaluation_time,state_mu};
        auto prior_missing=candidate.conflict.missing;
        if (!std::getenv("STDGEN_DEFER_ONLY") &&
            repair_layout(candidate.p,candidate.conflict,candidate.forest,candidate.trial,candidate.variant,
                          candidate.cross,candidate.occupied)) return true;
        // A tiled assembly depends on keeping its solved subtrees. Leave
        // ordinary placements their full independent restart population.
        placement::RouteConflict next;
        std::vector<NetRoute> partial;
        bool solved=!stop_search() && try_deep(candidate.p,candidate.trial,candidate.variant,candidate.conflict.missing,
                                          false,candidate.cross,candidate.occupied,{},&next,&partial,
                                          candidate.p.route_seeds ? &candidate.forest : nullptr);
        if (!solved && !stop_search() && !std::getenv("STDGEN_DEFER_ONLY") &&
            next.missing && next.missing<candidate.conflict.missing && !partial.empty()) {
            search_log("deep-feedback trial=",candidate.trial," prior_missing=",candidate.conflict.missing,
                       " missing=",next.missing);
            solved=repair_layout(candidate.p,next,partial,candidate.trial,candidate.variant,
                                 candidate.cross,candidate.occupied);
        }
        if (prior_missing>candidate.conflict.missing && candidate.conflict.missing<=2)
            search_log("feedback-escalate trial=",candidate.trial," prior_missing=",prior_missing,
                       " missing=",candidate.conflict.missing," accepted=",solved);
        return solved;
    };
    auto evaluate_layout=[&](const Placement& model,std::vector<RepairSeed>* pending=nullptr,bool comparing=false) {
        if (stop_search()) return false;
        Timer evaluate{evaluation_time,state_mu};
        std::set<int> occupied;
        for (auto band:{&model.n,&model.p}) for (const auto& d:*band) occupied.insert(d.row);
        if (occupied.size()!=size_t(cfg.rows) || *occupied.begin()!=0 || *occupied.rbegin()!=cfg.rows-1)
            return false;
        const auto counts=placement::signal_counts(model);
        const int cross=counts.crossings;
        auto p=model;
        // Aligned seeds opt into extended PO; ordinary candidates keep their original contour.
        if (cfg.fixed_width_nm) p.width=2*(cfg.fixed_width_nm/57-2);
        else if (!p.packed_rows) reserve_access_sites(p,cfg.rows);
        auto key=placement::layout_key(p);
        {
            std::lock_guard lock(state_mu);
            if (!seen.insert(std::move(key)).second) return false;
        }
        std::vector<std::vector<int>> offsets;
        for (int r=0;r<cfg.rows;++r) {
            if (stop_search()) return false;
            std::string failure;
            offsets.push_back(row_offsets(p,r,failure));
            if (offsets.back().empty()) {
                search_log("OD placement rejected row=",r," ",failure);
                return false;
            }
        }
        int cell_width=width(p);
        if (cfg.fixed_width_nm && (cell_width!=2*cfg.fixed_width_nm || model.width>p.width))
            throw std::logic_error("placement exceeds fixed cell width");
        unsigned trial;
        {
            std::lock_guard lock(state_mu);
            trial=++trials;
        }
        search_log("native-layout trial=",trial," source=",p.route_seeds ? "tiles":p.from_row_trails ? "trails":"blocks",
                   " intended_columns=",model.width," printed_cpp=",cell_width/pitch," width_nm=",cell_width/2," requested_rows=",cfg.rows,
                   " occupied_rows=",occupied.size()," cross_row_signals=",cross," cap=M",cfg.max_metal_layer);
        if (p.compaction.row>=0)
            search_log("compacted-layout trial=",trial," parent_cpp=",p.compaction.parent_cpp,
                       " row=",p.compaction.row," first_shifted_column=",p.compaction.cut,
                       " removed_cpp=",p.compaction.removed/2," printed_cpp=",cell_width/pitch);
        bool wrote=false;
        auto base=p;
        std::optional<RepairSeed> best;
        const bool request_conflict=!cfg.negotiated_routing && cfg.fixed_devices.empty() &&
                                    !std::getenv("STDGEN_DISABLE_PLACE_REPAIR");
        auto retain=[&](unsigned variant,placement::RouteConflict& conflict,const std::vector<NetRoute>& forest) {
            if (conflict.missing && conflict.missing*3<=forest.size() &&
                (!best || conflict.missing<best->conflict.missing))
                best=RepairSeed{p,std::move(conflict),forest,trial,variant,cross,occupied};
        };
        // A shift tuple and contact mode fix all FEOL and access domains for this model.
        // Repeated seeds share the verdict; a different PODE contour is screened afresh.
        struct Screen { std::shared_ptr<const RowRouteInputs> inputs; bool rejected=false; };
        std::map<std::tuple<std::vector<int>,bool,bool,int>,Screen> screens;
        // The SA pool has already explored row translations. Try each distinct
        // contact/PO mode once before moving to the next ranked packing.
        const unsigned variants=p.packed_rows ? (cfg.sat_fallback ? 2u:4u):16u;
        for (unsigned attempt=0;attempt<variants+(cfg.sat_fallback?0:cfg.rows) && Clock::now()<deadline;++attempt) {
            // Try the optional MD aperture alongside the original planned
            // contact mapping. Keep their route seeds and cache keys distinct.
            const unsigned bridge_attempt=p.packed_rows ? 1:0;
            const bool local_bridge=!cfg.sat_fallback && attempt>=bridge_attempt && attempt<bridge_attempt+cfg.rows;
            const unsigned ordinal=(!cfg.sat_fallback && attempt>=bridge_attempt+cfg.rows) ? attempt-cfg.rows:attempt;
            const unsigned variant=local_bridge ? variants+attempt-bridge_attempt :
                p.packed_rows && !cfg.sat_fallback ? (ordinal+variants-1)%variants : ordinal;
            if (stop_search()) break;
            p=base;
            std::vector<int> shifts;
            unsigned choice=trial+(local_bridge?0:variant/2);
            for (int r=0;r<cfg.rows;++r) {
                const auto& options=offsets[r];
                int shift=cfg.fixed_devices.empty()?options[choice%options.size()]:0;
                if (std::find(options.begin(),options.end(),shift)==options.end()) return false;
                choice/=options.size();
                shifts.push_back(shift);
                for (auto band:{&p.n,&p.p}) for (auto& d:*band) if (d.row==r) d.x+=shift;
            }
            p.plan_contacts=local_bridge || (variant%2)!=0;
            if (!cfg.sat_fallback && variant>=(p.packed_rows ? 2u:8u)) p.extend_pode=true;
            p.signal_bridge_row=local_bridge ? int(attempt-bridge_attempt):-1;
            if (local_bridge && row_view(p,p.signal_bridge_row).md_bridge<0) continue;
            auto [screen,fresh]=screens.try_emplace(std::make_tuple(shifts,p.plan_contacts,p.extend_pode,p.signal_bridge_row));
            if (fresh) screen->second.inputs=prepare_row_route(cell,p,cfg,screen->second.rejected);
            auto route_start=Clock::now();
            search_log("route-begin trial=",trial," variant=",variant);
            bool exhausted=false;
            WindowBudget local_window{deadline,{},0,{}};
            std::filesystem::path folder,record;
            std::vector<NetRoute> routes;
            const bool cpo_rejected=screen->second.rejected;
            bool restored=false;
            {
                std::lock_guard lock(state_mu);
                folder=checkpoint.layout(p);
                record=checkpoint.attempt(folder,p,seed+variant);
                if (!cpo_rejected) restored=checkpoint.restore(record,routes,exhausted);
            }
            if (cpo_rejected) {
                search_log("layout-screen rejected trial=",trial," variant=",variant," mandatory double MP");
            } else if (restored) {
                search_log("checkpoint-population-hit trial=",trial," variant=",variant);
            } else if (screen->second.inputs) {
                // This certificate applies only to this exact set of landing
                // domains. Other contact modes and translated rows stay live.
                if (!cfg.sat_fallback && !cfg.negotiated_routing) {
                    std::string evidence;
                    if (gate_landing_failure(*screen->second.inputs,evidence)) {
                        search_log("gate assignment rejected trial=",trial," variant=",variant," ",evidence);
                        continue;
                    }
                    if (auto row=compulsory_cut_failure(*screen->second.inputs,evidence)) {
                        search_log("layout preflight rejected trial=",trial," variant=",variant,
                                   " row=",*row," compulsory_sites=",evidence);
                        continue;
                    }
                }
                placement::RouteConflict conflict;
                routes=screen_route(p,variant,cfg.sat_fallback ? &exhausted : nullptr,
                                    screen->second.inputs,local_window,layout_cancel,request_conflict ? &conflict:nullptr);
                if (cfg.snapshots && !routes.empty())
                    cfg.snapshots->observe(cell,cfg,p,"screen",trial,variant,seed+variant,routes,
                                           request_conflict ? &conflict:nullptr,p.route_seeds.get());
                if (local_window.rows.empty()) retain(variant,conflict,routes);
                std::lock_guard lock(state_mu);
                if (!stop_search()) checkpoint.save(record,trial,variant,cell_width/2,routes,exhausted);
            }
            if (stop_search()) break;
            auto remember=[&](int missed) {
                if (!cfg.sat_fallback || (routes.empty() && !cpo_rejected)) return;
                std::string signature;
                for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band)
                    signature+=d.fet.name+"@"+std::to_string(d.x)+","+std::to_string(d.row)+","+std::to_string(d.flipped)+";";
                auto expanded=p; expanded.extend_pode=true;
                auto seams=gate_windows(expanded,cfg.rows);
                int common=0;for (const auto& cols:seams.seams)
                    common+=std::count_if(cols.begin(),cols.end(),[&](int a){return a>pitch/2 && a<width(p)-pitch/2;});
                if (std::any_of(seams.stops.begin(),seams.stops.end(),[](const auto& row){return !row.empty();}))
                    expanded.plan_contacts=true;
                // Prefer the more compact fully routed trial before counting optional
                // PO openings. Under a fixed width this preserves the prior ranking.
                std::lock_guard lock(state_mu);
                if (tried.count(signature)) return;
                if (checkpoint.proved_unsat(checkpoint.sat_file(folder,expanded))) return;
                Retry entry{std::move(expanded),signature,{missed,cell_width,-common,!p.plan_contacts},trial,variant,cross,occupied};
                auto prior=std::find_if(shortlist.begin(),shortlist.end(),[&](auto& item){return item.key==signature;});
                if (prior!=shortlist.end()) {
                    if (prior->score<=entry.score) return;
                    shortlist.erase(prior);
                }
                shortlist.push_back(std::move(entry));
                std::stable_sort(shortlist.begin(),shortlist.end(),[](auto& a,auto& b){return a.score<b.score;});
                if (shortlist.size()>size_t(cfg.sat_top_k)) shortlist.pop_back();
                if (missed<=1) sat_cv.notify_all();
            };
            auto missing=std::count_if(routes.begin(),routes.end(),[](const auto& r){return !r.connected;});
            double elapsed=std::chrono::duration<double>(Clock::now()-route_start).count();
            std::ostringstream line;
            line<<"route-result trial="<<trial<<" variant="<<variant<<" seconds="<<elapsed
                     <<" jobs="<<routes.size()<<" disconnected="<<missing<<" missing=";
            for (const auto& route:routes) if (!route.connected) line<<route.name<<',';
            search_log(line.str());
            bool access_failed=false;
            if (routes.empty() || missing) {
                if (cpo_rejected) remember(counts.signals);
                else if (exhausted) remember(missing);
                search_log("route rejected jobs=",routes.size()," disconnected=",missing);
            } else {
                const std::string method=local_window.rows.empty()?"native-":"window-";
                wrote=accept(p,routes,nullptr,local_window.rows.empty() ? nullptr : &local_window.rows,
                             method+std::to_string(trial)+"-"+std::to_string(variant),
                             seed+variant,cross,occupied,wrote,&access_failed);
                if (!wrote) remember(0);
            }
            if (comparing) break;
            if (!wrote && !routes.empty() && (!request_conflict || !best || !missing || cfg.sat_fallback)) {
                placement::RouteConflict deep_conflict;
                std::vector<NetRoute> partial;
                wrote=try_deep(p,trial,variant,missing,access_failed,cross,occupied,screen->second.inputs,
                               request_conflict ? &deep_conflict : nullptr,request_conflict ? &partial : nullptr);
                retain(variant,deep_conflict,partial);
            }
            // A tile already has a complete contact plan. Keep the high
            // quality forest for repair before sampling another assembly.
            if (p.route_seeds && best && attempt==0) break;
            if (wrote && !cfg.emit_route_alternatives) break;
        }
        if (!comparing && cfg.fixed_devices.empty() && !wrote && best && !stop_search() && Clock::now()<deadline) {
            if (!pending) return repair(std::move(*best));
            std::lock_guard lock(state_mu);
            pending->push_back(std::move(*best));
        }
        return wrote;
    };
    // The main thread owns placement and is the only writer of feedback.deadline.
    // Background retries take a snapshot under state_mu.
    Clock::duration callback_time{};
    const bool refine=cfg.global_placer=="sa" && cfg.fixed_devices.empty() &&
                      !cfg.sat_fallback && !cfg.emit_route_alternatives;
    if (refine) {
        if (!cfg.negotiated_routing && !cfg.fixed_width_nm)
            feedback.compare_wiring=[&]{return upper_wiring;};
        int n=std::count_if(cell.devices.begin(),cell.devices.end(),[](const Fet& f){return !f.pmos;});
        int fingers=std::max(n,int(cell.devices.size())-n);
        const int gates=(fingers+cfg.rows-1)/cfg.rows;
        const int diffusion=(diffusion_lower_bound(cell)/pitch+cfg.rows-1)/cfg.rows;
        feedback.refinement_floor=cfg.fixed_width_nm ? 2*(cfg.fixed_width_nm/57-2)
                                                    : 2*std::max(gates,diffusion-2);
    }
    feedback.cancelled=[&]{return refine ? abort_sat.load() : stop_search();};
    feedback.batch_workers=layout_workers;
    feedback.try_route=[&](const Placement& p) {
        Timer callback{callback_time,state_mu};
        return evaluate_layout(p);
    };
    feedback.try_route_batch=[&](const std::vector<Placement>& batch) {
        Timer callback{callback_time,state_mu};
        const bool improving=refine && found.load();
        const auto prior_forest=refine && winner ? winner->route_seeds : nullptr;
        bool comparing=false;
        if (improving) {
            auto prior=winning_placement();
            const auto narrowest=std::min_element(batch.begin(),batch.end(),
                [](const auto& x,const auto& y){return width(x)<width(y);});
            if (narrowest==batch.end() || width(*narrowest)>width(*prior)) return prior;
            comparing=width(*narrowest)==width(*prior);
            if (comparing && !upper_wiring) return prior;
            cancel_flag=false;
        }
        // Only the batch owner changes the deadline. Same-width trials
        // get one short screen without Deep. Narrower layouts keep the full budget.
        const auto saved=deadline;
        if (comparing) deadline=std::min(deadline,Clock::now()+std::chrono::milliseconds(350));
        const auto count=std::min<size_t>(layout_workers,batch.size());
        std::vector<RepairSeed> pending;
        std::atomic<size_t> next{0};
        auto work=[&] {
            try {
                while (!stop_search() && Clock::now()<deadline) {
                    auto i=next.fetch_add(1,std::memory_order_relaxed);
                    if (i>=batch.size()) break;
                    evaluate_layout(batch[i],&pending,comparing);
                }
                // Give every primary a worker first. Each lane tries its best available
                // parent, then only the remaining near misses at this width.
                bool first=true;
                while (!stop_search() && Clock::now()<deadline) {
                    std::optional<RepairSeed> choice;
                    {
                        std::lock_guard lock(state_mu);
                        if (!pending.empty()) {
                            // Prefer a different terminal/cut signature at a
                            // tied gap. Never prune an untried placement.
                            auto rank=[&](const RepairSeed& candidate) {
                                bool repeated=diversify && candidate.conflict.missing<=2 &&
                                              escalated.count(conflict_key(candidate));
                                return std::make_tuple(candidate.conflict.missing,repeated,candidate.trial);
                            };
                            auto best=std::min_element(pending.begin(),pending.end(),[&](const auto& a,const auto& b){
                                return rank(a)<rank(b);
                            });
                            if (first || best->conflict.missing<=2) {
                                if (diversify && best->conflict.missing<=2) escalated.insert(conflict_key(*best));
                                choice=std::move(*best);
                                pending.erase(best);
                            }
                        }
                    }
                    if (!choice) break;
                    first=false;
                    repair(std::move(*choice));
                }
            } catch (...) {stop_workers(std::current_exception());}
        };
        if (count<=1) work();
        else {
            std::vector<std::future<void>> workers;
            try {
                for (size_t i=0;i<count;++i) workers.push_back(std::async(std::launch::async,work));
            } catch (...) {stop_workers(std::current_exception());}
            for (auto& worker:workers) worker.get();
        }
        {
            std::lock_guard lock(state_mu);
            if (worker_error) std::rethrow_exception(worker_error);
        }
        if (comparing) deadline=saved;
        // Only the batch owner refines a newly accepted forest. Keep the
        // original seed for placement contractions, and send any cheaper
        // wiring through the same geometry checks and publication order.
        auto accepted=winning_placement();
        if (refine && accepted && accepted->route_seeds &&
            prior_forest!=accepted->route_seeds && Clock::now()<deadline) {
            const auto& p=*accepted;
            auto until=std::min(deadline,Clock::now()+std::chrono::milliseconds(150));
            auto routes=route_whole(cell,p,cfg,seed,until,nullptr,nullptr,nullptr,{},nullptr,
                                    RouteEffort::Shorten,&abort_sat,nullptr,p.route_seeds.get());
            if (!routes.empty()) {
                std::set<int> occupied;
                for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band) occupied.insert(d.row);
                accept(p,routes,nullptr,nullptr,"shorten",seed,placement::signal_counts(p).crossings,occupied,false);
            }
        }
        return accepted;
    };

    // Called with state_mu held. Claim and remove the best eligible entry in
    // one operation, leaving shortlist capacity for future untried candidates.
    auto claim_retry=[&](bool background)->std::optional<Retry> {
        if (shortlist.empty() || tried.size()>=size_t(cfg.sat_top_k)) return {};
        const auto missed=std::get<0>(shortlist.front().score);
        if (background && (missed>1 || (missed>0 && cfg.sat_top_k>=2 &&
            tried.size()+1==size_t(cfg.sat_top_k)))) return {};
        auto item=std::move(shortlist.front());
        shortlist.erase(shortlist.begin());
        tried.insert(item.key);
        return item;
    };
    auto retry=[&](const Retry& item,bool background) {
        Timer evaluate{evaluation_time,state_mu};
        const auto* name=background ? "async-sat" : "sat";
        search_log(name,"-attempt trial=",item.trial," variant=",item.variant," missing=",std::get<0>(item.score),
                   " common_gates=",-std::get<2>(item.score));
        const auto until=search_deadline();
        const auto windows=gate_windows(item.p,cfg.rows);
        size_t stops=0;
        for (const auto& row:windows.stops) stops+=row.size();
        if (stops && Clock::now()<until && !cancel_flag.load()) {
            WindowBudget local_window{until,{},0,{}};
            auto nets=screen_route(item.p,item.variant,nullptr,{},local_window,&cancel_flag);
            auto misses=std::count_if(nets.begin(),nets.end(),[](const auto& n){return !n.connected;});
            search_log("pode-population stops=",stops," nets=",nets.size()," missing=",misses);
            bool access_failed=false;
            const auto* cuts=local_window.rows.empty() ? nullptr : &local_window.rows;
            if (!nets.empty() && !misses && accept(item.p,nets,nullptr,cuts,
                std::string(cuts ? "window-pode-" : "pode-")+std::to_string(item.trial),
                seed+item.variant,item.cross,item.occupied,false,&access_failed)) {
                if (background) search_log("async-sat-result accepted=pode-population trial=",item.trial);
                return true;
            }
            if (!nets.empty() && try_deep(item.p,item.trial,item.variant,misses,access_failed,
                                          item.cross,item.occupied,{})) {
                if (background) search_log("async-sat-result accepted=deep trial=",item.trial);
                return true;
            }
        }
        SatRoute result;
        const auto before=Clock::now();
        auto routes=route_whole(cell,item.p,cfg,seed+item.variant,
            before+std::chrono::seconds(cfg.sat_seconds),&result,nullptr,nullptr,{},nullptr,
            RouteEffort::Screen,&cancel_flag);
        const auto spent=Clock::now()-before;
        if (result.status==SatStatus::Sat && spent>std::chrono::seconds(cfg.sat_seconds)) {
            result.status=SatStatus::Timeout;
            result.detail="SAT result arrived after the attempt deadline";
        }
        const double elapsed=std::chrono::duration<double>(spent).count();
        {
            std::lock_guard lock(state_mu);
            if (!background && cfg.seconds) deadline+=spent;
            sat_time+=spent;
            if (!(result.status==SatStatus::Timeout && cancel_flag.load())) {
                auto record=checkpoint.sat_file(checkpoint.layout(item.p),item.p);
                checkpoint.sat_result(record,result.status==SatStatus::Unsat,int(result.status),elapsed,result.detail);
            }
        }
        search_log(name,"-result status=",int(result.status)," seconds=",elapsed," ",result.detail);
        return result.status==SatStatus::Sat &&
            accept(item.p,routes,&result.rows,nullptr,"sat-"+std::to_string(item.trial)+"-"+std::to_string(item.variant),
                   seed+item.variant,item.cross,item.occupied,false);
    };
    auto try_best=[&](unsigned limit)->std::optional<Placement> {
        while (!found.load() && !abort_sat.load()) {
            std::optional<Retry> item;
            {
                std::lock_guard lock(state_mu);
                if (tried.size()>=limit) break;
                item=claim_retry(false);
            }
            if (!item || retry(*item,false)) break;
        }
        return winning_placement();
    };
    feedback.finish_seed_batch=[&] {
        Timer callback{callback_time,state_mu};
        return try_best(cfg.sat_top_k/2);
    };
    auto sat_worker=[&] {
        try {
            for (;;) {
                std::optional<Retry> item;
                {
                    std::unique_lock lock(state_mu);
                    sat_cv.wait(lock,[&] {
                        if (found.load() || abort_sat.load() || placement_done) return true;
                        item=claim_retry(true);
                        return item.has_value();
                    });
                }
                if (!item) return;
                retry(*item,true);
            }
        } catch (...) {stop_workers(std::current_exception());}
    };
    auto report_time=[&] {
        std::lock_guard lock(state_mu);
        const auto total=Clock::now()-start;
        const auto sat=sat_time+window_time;
        auto seconds=[](Clock::duration d){return std::chrono::duration<double>(d).count();};
        search_log("search-time placement_s=",seconds(placement_time-callback_time)," route_s=",seconds(route_time),
                   " other_candidate_s=",seconds(evaluation_time-route_time-sat)," total_s=",seconds(total),
                   " main_s=",seconds(layout_workers==1 && !async_sat_workers ? total-sat : placement_time),
                   " sat_s=",seconds(sat));
    };
    AsyncSatPool pool([&]{stop_workers();});
    try {
        pool.start(async_sat_workers,sat_worker);
        std::exception_ptr exhausted;
        try {
            Timer placing{placement_time,state_mu};
            if (cfg.fixed_devices.empty()) {
                place(cell,cfg,&feedback);
            }
            else if (!feedback.try_route(read_fixed_devices(cell,cfg)))
                throw std::runtime_error("fixed device placement exhausted");
        } catch (const std::runtime_error& e) {
            const std::string message=e.what();
            if (message.find("exhausted")==std::string::npos && message.find("timeout")==std::string::npos &&
                message.find("deadline")==std::string::npos) throw;
            exhausted=std::current_exception();
        }
        {
            std::lock_guard lock(state_mu);
            placement_done=true;
        }
        sat_cv.notify_all();
        pool.join();
        {
            std::lock_guard lock(state_mu);
            if (worker_error) std::rethrow_exception(worker_error);
            if (exhausted && !found.load() && shortlist.empty() && tried.empty())
                std::rethrow_exception(exhausted);
        }
        if (exhausted && !found.load()) {
            if (!try_best(cfg.sat_top_k)) throw std::runtime_error("no top-K SAT candidate passed native gates");
        }
    } catch (...) {
        stop_workers();
        pool.join();
        report_time();
        throw;
    }
    if (refine && winner && winner->route_seeds && Clock::now()<deadline) {
        Timer timer{route_time,state_mu};
        unsigned candidate=0;
        placement::refine_routed(cell,cfg,feedback,winner,seed,[&](const Placement& p,const auto& routes,unsigned trial_seed) {
            std::set<int> occupied;
            for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band) occupied.insert(d.row);
            if (occupied.size()!=size_t(cfg.rows)) return;
            accept(p,routes,nullptr,nullptr,"refine-"+std::to_string(++candidate),trial_seed,
                   placement::signal_counts(p).crossings,occupied,false);
        });
    }
    report_time();
}
#endif
}
