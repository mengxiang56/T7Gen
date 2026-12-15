#include "tech/tsmc7/od_budget.hpp"
#include "routing/detail.hpp"
#include "tech/tsmc7/single_row_geometry.hpp"
#include "routing/single_row_contacts.hpp"
#include "tech/tsmc7/channel.hpp"
#include "tech/tsmc7/islands.hpp"
#include "tech/tsmc7/trails.hpp"
#include "tech/tsmc7/trunk.hpp"
#include "tech/tsmc7/bus_route.hpp"
#include "tech/tsmc7/gate_coloring.hpp"
#include "tech/tsmc7/access.hpp"
#include "tech/tsmc7/pin_access.hpp"
#include <algorithm>
#include <iostream>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace stdgen {
using namespace routing_detail;

namespace {
struct ByJumpsAndAccess {
    bool operator()(const n7::AccessScore& a,const n7::AccessScore& b) const {
        return std::tie(a[1],a[0],a[2],a[3],a[4])<std::tie(b[1],b[0],b[2],b[3],b[4]);
    }
};
using WidthChoices=std::map<int,std::multimap<n7::AccessScore,H240Candidate,ByJumpsAndAccess>>;

static void remember_route(WidthChoices& feasible,const Placement& p,
                       const std::vector<NetRoute>& r,const n7::AccessScore& score) {
    if (!n7::contacts_clear(p,r)) return;
    auto& choices=feasible[n7::width(p)];

    auto [begin,end]=choices.equal_range(score);
    for (auto it=begin;it!=end;++it) {
        const auto& existing=it->second;
        const auto& q=existing.placement;
        auto geometry=[](const Placement& a) {
            return std::tie(a.md_bridge,a.bridge_source_n,a.bridge_source_p,a.gap_strap,
                            a.m2_jumps,a.flexible_contacts,a.plan_contacts,a.inner_access_col,a.inner_access_track);
        };
        auto same_row=[](const auto& a,const auto& b) {
            return std::equal(a.begin(),a.end(),b.begin(),b.end(),[](const Placed& x,const Placed& y) {
                return x.fet.name==y.fet.name && x.x==y.x && x.flipped==y.flipped;
            });
        };
        if (geometry(q)!=geometry(p) || existing.routes.size()!=r.size() ||
            !same_row(q.n,p.n) || !same_row(q.p,p.p)) continue;
        bool same=true;
        for (size_t i=0;same && i<r.size();++i) {
            const auto& a=existing.routes[i];const auto& b=r[i];
            auto point=[](const Point& u,const Point& v){return u.col==v.col && u.y==v.y && u.z==v.z;};
            same=a.name==b.name && point(a.pin,b.pin) && a.edges.size()==b.edges.size()
                && std::equal(a.terminals.begin(),a.terminals.end(),b.terminals.begin(),b.terminals.end(),point)
                && std::equal(a.edges.begin(),a.edges.end(),b.edges.begin(),[&](const auto& u,const auto& v){
                    return point(u.first,v.first) && point(u.second,v.second);
                });
        }
        if (same) return;
    }
    choices.emplace(score,H240Candidate{p,r,score[1]});
}

// Choose a contact track for every mandatory gate before growing any M0
// branches. A mixed diffusion/gate group (a local strap) keeps its options;
// its actual contacts are checked again with the completed route.
template<class Evaluate>
static void route_gate_patterns(const Cell& cell, Placement p,Evaluate&& evaluate,int quota,Config::Clock::time_point deadline) {
    auto jobs=build_jobs(cell,p);
    std::map<int,int> allowed;
    for (const auto& job:jobs) for (const auto& group:job.contacts) {
        if (group.empty()) return;
        int col=group.front().col,mask=0;
        if (!(col%2)) continue;
        for (auto node:group) {
            if (node.col!=col || (node.track!=4 && node.track!=6)) {mask=0;break;}
            mask|=1<<(node.track/2);
        }
        if (!mask) continue;
        if (!allowed.emplace(col,mask).second) return; // one tap per split gate column
    }
    const n7::GateContext context(p);
    std::vector<std::pair<int,int>> columns(allowed.begin(),allowed.end());
    n7::GateSites pattern;
    unsigned examined=0;
    int emitted=0;
    auto choose=[&](auto&& self,size_t i)->void {
        if (Config::Clock::now()>=deadline || emitted>=quota || ++examined>4096) return;
        if (i<columns.size()) {
            auto [col,mask]=columns[i];
            int preferred=(i%2) ? 4 : 6;
            for (int t:{preferred,10-preferred}) if (mask&(1<<(t/2))) {
                pattern.emplace_back(col,t);
                if (context.valid(pattern,false)) self(self,i+1);
                pattern.pop_back();
            }
            return;
        }
        if (!context.valid(pattern)) return;
        auto fixed=jobs;
        for (auto& job:fixed) {
            for (auto& group:job.contacts) {
                group.erase(std::remove_if(group.begin(),group.end(),[&](auto n) {
                    auto pos=std::lower_bound(pattern.begin(),pattern.end(),std::make_pair(n.col,0));
                    return pos!=pattern.end() && pos->first==n.col && pos->second!=n.track;
                }),group.end());
                if (group.empty()) return;
            }
            job.spanning_tree.clear();make_spanning_tree(job);
        }
        ++emitted;
        p.m2_jumps=false;
        auto trunk=n7::route_trunks(p,fixed);
        if (trunk) evaluate(p,std::move(*trunk));
        for (int track:{-1,2,8,4,6}) {
            p.m2_jumps=track>=0;p.jump_track=std::max(0,track);
            for (unsigned seed=0;seed<2;++seed)
                if (Config::Clock::now()<deadline) evaluate(p,search_routes(cell,p,true,seed,&fixed,deadline));
        }
    };
    choose(choose,0);
}

template<class Evaluate>
static void search_widths(const Cell& cell,int ceiling,
                          const WidthChoices& feasible,Evaluate&& evaluate,Config::Clock::time_point deadline) {
    int lower=n7::diffusion_lower_bound(cell);
    // The preceding probes supply an upper bound. Revisit compact orders even
    // when the first electrically clean placement had excellent pin access.

    int upper=feasible.empty() ? ceiling : feasible.begin()->first;
    std::map<int,std::pair<int,int>> audit;
    if (feasible.empty() || upper>lower || feasible.begin()->second.begin()->first[1]>0) {
        auto orders=n7::island_orders(cell,true,deadline);
        for (int budget=lower;budget<=ceiling && Config::Clock::now()<deadline;budget+=n7::pitch) {
            auto paired=n7::paired_trails(cell,budget/n7::pitch);
            auto staggered=n7::staggered_trails(cell,budget/n7::pitch);
            paired.insert(paired.end(),std::make_move_iterator(staggered.begin()),std::make_move_iterator(staggered.end()));
            orders.insert(orders.end(),std::make_move_iterator(paired.begin()),std::make_move_iterator(paired.end()));
        }
        const auto unpadded=orders.size();
        for (size_t i=0;i<unpadded;++i) {
            if (n7::width(orders[i])+n7::pitch>ceiling) continue;
            auto shifted=orders[i];
            shifted.extra_routing_site=true;
            orders.push_back(shifted);
            shifted.extra_routing_site=false;
            for (auto* row:{&shifted.n,&shifted.p}) for (auto& d:*row) d.x+=2;
            shifted.width+=2;
            orders.push_back(std::move(shifted));
        }
        std::stable_sort(orders.begin(),orders.end(),[](const auto& a,const auto& b){return n7::width(a)<n7::width(b);});
        std::set<std::vector<std::tuple<std::string,int,bool>>> seen;
        for (const auto& order:orders) {
            int w=n7::width(order);
            if (w>ceiling || Config::Clock::now()>=deadline) break;
            // Spend the larger search budget on the narrowest orders first. Also retain a
            // small set of fallback orders at each larger integer site width.
            auto& [inspected,routed]=audit[w];
            if (w>upper && inspected>=8) continue;
            if (w==lower && inspected>=12 && feasible.count(w) && feasible.at(w).size()>=24) continue;
            std::vector<std::tuple<std::string,int,bool>> signature;
            signature.emplace_back("",w,false);
            for (auto* row:{&order.n,&order.p}) for (auto& d:*row)
                signature.emplace_back(d.fet.name,d.x,d.flipped);
            if (!seen.insert(std::move(signature)).second) continue;
            ++inspected;
            if (inspected<=16 && w<=upper) {
                auto patterned=order;patterned.plan_contacts=true;patterned.flexible_contacts=true;
                route_gate_patterns(cell,patterned,evaluate,4,deadline);
            }
            for (auto candidate:contact_variants(order)) {
                if (w<=upper && w<=13*n7::pitch && !n7::long_od_gaps(candidate)) {
                    auto tree=n7::route_trunks(candidate,build_jobs(cell,candidate));
                    if (tree) evaluate(candidate,std::move(*tree));
                }
                for (int track:{-1,2,8,4,6}) {
                    candidate.m2_jumps=track>=0;
                    candidate.jump_track=std::max(0,track);
                    for (bool gate_access:{false,true}) {
                        if (gate_access && std::none_of(cell.devices.begin(),cell.devices.end(),n7::local_short)) break;
                        candidate.gate_strap_access=gate_access;
                        int seed_count=track<0 && w<=upper ? 3 : 1;
                        for (int seed=0;seed<seed_count;++seed) {
                            if (Config::Clock::now()>=deadline) return;
                            auto trial=search_routes(cell,candidate,true,seed,nullptr,deadline);
                            if (track<0 && std::all_of(trial.begin(),trial.end(),[](const auto& n){return n.connected;})) {
                                std::vector<const NetRoute*> owners;
                                for (auto& net:trial) owners.push_back(&net);
                                auto window=n7::contact_window(owners,n7::last_column(candidate),candidate.md_bridge);
                                auto fixed=candidate;
                                fixed.cmd_sites=std::move(window.sites);
                                evaluate(fixed,search_routes(cell,fixed,true,seed,nullptr,deadline));
                            }
                            evaluate(candidate,std::move(trial));
                            // The two sides of a 57 nm opening are coupled.
                            // Assign their legal phase before choosing taps; leave
                            // the rest of the CMD contour to the dynamic program.
                            int c=candidate.md_bridge;
                            if (track<0 && seed==0 && c>=2 && c<n7::last_column(candidate)) {
                                for (int side:{1,2}) {
                                    auto fixed=candidate;
                                    fixed.cmd_sites.assign(n7::last_column(candidate)/2+1,-1);
                                    fixed.cmd_sites[c/2-1]=side;fixed.cmd_sites[c/2]=3;
                                    fixed.cmd_sites[c/2+1]=3-side;
                                    evaluate(fixed,search_routes(cell,fixed,true,seed,nullptr,deadline));
                                }
                            }
                        }
                    }
                }
            }
            if (feasible.count(w)) routed=feasible.at(w).size();
            if (!feasible.empty()) upper=feasible.begin()->first;
        }
    }
    for (auto [w,count]:audit) std::cout<<"H240 width search: "<<w/2<<" nm, "<<count.first<<" orders, "<<count.second<<" viable choices\n";
    std::cout<<"H240 diffusion width lower bound: "<<lower/2<<" nm\n";
}
} // namespace

std::vector<n7::ChannelNet> n7::channel_contacts(const Cell& cell,const Placement& order) {
    std::vector<ChannelNet> nets;
    for (const auto& job:build_jobs(cell,order,false)) {
        ChannelNet net{job.name,job.external,{}};
        for (const auto& group:job.contacts) {
            net.contacts.emplace_back();
            for (auto pt:group) net.contacts.back().emplace_back(pt.col,pt.track);
        }
        nets.push_back(std::move(net));
    }
    return nets;
}

// Try the transistor-limited footprint first. A mirror changes pin access and
// the route order even when the two device stripes have symmetric margins.
std::vector<NetRoute> route_h240(const Cell& cell, Placement& layout, const Config& config,
                                std::vector<H240Candidate>* alternatives, bool probe_minimum, n7::RowGeometry* verified_geometry) {
    // Keep the SMT device order and shared diffusion. Separate adjacent islands
    // sufficiently for two edge gates and a 49 nm OD gap on the H240 grid.
    std::map<int,unsigned> bands;
    for (const auto& d : layout.n) bands[d.x] |= 1;
    for (const auto& d : layout.p) bands[d.x] |= 2;
    std::map<int,int> sites;
    int x=0;
    for (auto it=bands.begin(); it!=bands.end(); ++it) {
        if (it!=bands.begin()) {
            auto prev=std::prev(it);
            x += it->first-prev->first==2 && it->second==prev->second ? 2 : 6;
        }
        sites[it->first]=x;
    }
    for (auto* devices : {&layout.n,&layout.p})
        for (auto& d : *devices) d.x=sites.at(d.x);
    layout.width=x+2;
    if (layout.reported_width>=0) layout.reported_width=layout.width+1;
    bool separated=layout.width!=2*int(layout.n.size()) || layout.width!=2*int(layout.p.size());
    const Placement primary = layout;
    Placement mirror = primary;
    for (auto* devices : {&mirror.n,&mirror.p}) {
        for (auto& device : *devices) {
            device.x = primary.width-device.x-2;
            device.flipped = !device.flipped;
        }
    }
    std::vector<NetRoute> routes;
    std::pair<int,int> best{std::numeric_limits<int>::max(),0};
    n7::AccessScore access{};
    // Width is the outer key. The access score only compares feasible routes
    // at the same physical width. Keep wider witnesses for signoff fallback.
    WidthChoices feasible;
    int evaluated_jumpers=0;
    auto finished=[&]() {
        if (best.first || best.second) return false;
        return !layout.m2_jumps || (access[0]==0 && access[1]<=1 && access[2]==0) || evaluated_jumpers>=96;
    };
    std::map<std::vector<int>,n7::GateAssignment> gate_checks;
    // Keep rare compact metal trees even when their first via-family
    // assignment fails. Rank them by crossovers and actual VIA0 landings.
    auto metal_cost=[](const std::vector<NetRoute>& nets,int width) {
        std::set<std::pair<int,int>> vias;
        for (const auto& net:nets) for (const auto& [a,b]:net.edges)
            for (const auto& pt:{a,b}) if (pt.z==2) vias.emplace(pt.col,pt.y);
        return std::make_pair(int(n7::TopMetal(nets,width).bars.size()),int(vias.size()));
    };
    std::map<int,std::multimap<std::pair<int,int>,H240Candidate>> family_fallbacks;
    auto assign_contacts=[&](Placement& p,const std::vector<NetRoute>& nets) {
        n7::GateContext context(p,config.library_neighbors);
        auto taps=n7::routed_gates(nets);
        std::vector<int> key{context.w};
        for (auto rail:context.rails) key.push_back(rail.cy==34 ? -rail.cx : rail.cx);
        key.push_back(0);
        for (auto [c,t]:taps) key.push_back(10*c+t);
        key.push_back(-1);
        std::vector<n7::GateVia> diffusion;
        for (const auto& net:nets) for (auto pt:net.terminals) if (!(pt.col%2)) {
            key.push_back(10*pt.col+pt.y/18);
            diffusion.push_back({n7::x(pt.col),n7::y(pt.y/18),16,16});
        }
        auto [it,fresh]=gate_checks.try_emplace(std::move(key));
        if (fresh) it->second=n7::assign_gates(context,taps,std::move(diffusion),probe_minimum);
        if (fresh && !it->second.valid && (feasible.empty() || context.w<=feasible.begin()->first)
            && n7::contacts_clear(p,nets)) {
            auto& pool=family_fallbacks[context.w];
            auto cost=metal_cost(nets,context.w);
            if (pool.size()<64 || cost<pool.rbegin()->first) {
                pool.emplace(cost,H240Candidate{p,nets,cost.first});
                if (pool.size()>64) pool.erase(std::prev(pool.end()));
            }
        }
        p.gate_vd_columns=it->second.vd;
        return it->second.valid;
    };
    const bool has_rail_caps=std::any_of(cell.devices.begin(),cell.devices.end(),n7::rail_capacitor);
    auto evaluate = [&](Placement candidate, std::vector<NetRoute> trial) {
        if (has_rail_caps && !n7::supply_gates_connected(candidate)) return false;
        std::vector<const NetRoute*> connected;
        for (const auto& net : trial) if (net.connected) connected.push_back(&net);
        std::pair<int,int> quality{
            static_cast<int>(trial.size()-connected.size()),
            (candidate.plan_contacts ? n7::contact_window(connected,n7::last_column(candidate),candidate.md_bridge).conflicts : 0)+
            n7::long_od_gaps(candidate)+n7::plan_cuts(connected,n7::width(candidate)).violations};
        if (quality==std::make_pair(0,0) &&
            (!assign_contacts(candidate,trial) || !n7::printable_single_devices(candidate,trial))) ++quality.second;
        n7::AccessScore score{};
        if (candidate.m2_jumps && quality==std::make_pair(0,0)) {
            score=n7::escape_score(trial,n7::width(candidate));
            ++evaluated_jumpers;
        }
        if (quality==std::make_pair(0,0)) {
            auto pin_score=score[1] ? score : n7::m1_pin_score(trial,candidate.m2_jumps);
            remember_route(feasible,candidate,trial,pin_score);
        }
        if (quality < best || (quality==best && score<access)) {
            access=score;
            best = quality;
            layout = candidate;
            routes = std::move(trial);
        }
        return finished();
    };
    auto try_layout = [&](const Placement& candidate,bool probe=false) {
        if (Config::Clock::now()>=config.deadline) return true;
        auto trial=search_routes(cell,candidate,probe,0,nullptr,config.deadline);
        if (!candidate.plan_contacts) return evaluate(candidate,std::move(trial));
        std::vector<const NetRoute*> active;
        for (const auto& net:trial) if (net.connected) active.push_back(&net);
        auto window=n7::contact_window(active,n7::last_column(candidate),candidate.md_bridge);
        if (evaluate(candidate,std::move(trial))) return true;
        auto fixed=candidate;
        fixed.cmd_sites=std::move(window.sites);
        return evaluate(fixed,search_routes(cell,fixed,true,0,nullptr,config.deadline));
    };
    const int lower_bound=n7::diffusion_lower_bound(cell);
    if (probe_minimum) {
        if (n7::width(primary)!=lower_bound) return {};
        auto probe_buses=[&](Placement order) {
            order.flexible_contacts=true;
            n7::route_buses(order,build_jobs(cell,order,false),evaluate);
        };
        probe_buses(primary);
        probe_buses(mirror);
        // A row of parallel fingers can have a second diffusion phase with
        // identical gate order. Try it only when all shared boundaries match.
        if (feasible.empty()) {
            for (bool top:{false,true}) {
                auto order=primary;
                auto& row=top ? order.p : order.n;
                for (auto& d:row) d.flipped=!d.flipped;
                bool shared=true;
                for (size_t i=1;i<row.size();++i) {
                    const auto& a=row[i-1];const auto& b=row[i];
                    if ((a.flipped ? a.fet.drain : a.fet.source)!=(b.flipped ? b.fet.source : b.fet.drain)) shared=false;
                }
                if (shared) probe_buses(order);
            }
        }
    }
    if (!probe_minimum || feasible.empty()) {
        for (auto start:{primary,mirror}) {
            start.plan_contacts=true;start.flexible_contacts=true;
            route_gate_patterns(cell,start,evaluate,16,config.deadline);
        }
    }
    if (probe_minimum && feasible.empty()) {
        try_layout(primary,true);
        try_layout(mirror,true);
        if (feasible.empty()) return {};
    }
    if (!probe_minimum && !try_layout(primary,separated) && !try_layout(mirror,separated)) {
        std::set<std::string> active;
        for (const auto& net : routes) active.insert(net.name);
        const Placement* orientations[] = {&primary,&mirror};
        for (const auto* order : orientations) {
            if (!best.first && !best.second) break;
            auto candidate = *order;
            const auto lower = row_columns(order->n), upper = row_columns(order->p);
            for (int col=0;col<=order->width && (best.first || best.second);col+=2) {
                for (int track : {4,6}) {
                    const auto& stripe = track==4 ? lower : upper;
                    auto contact = stripe.find(col);
                    if (contact==stripe.end() || !active.count(contact->second)) continue;
                    candidate.inner_access_col = col;
                    candidate.inner_access_track = track;
                    if (try_layout(candidate,separated)) break;
                }
            }
        }
        // Retain the old even-site routing capacity for odd-site cells when
        // neither orientation nor a local MD extension resolved congestion.
        if ((best.first || best.second) && (n7::width(primary)/n7::pitch)%2) {
            auto padded = primary;
            padded.extra_routing_site = true;
            if (!try_layout(padded,separated)) {
                mirror.extra_routing_site = true;
                try_layout(mirror,separated);
            }
        }
    }
    if (!probe_minimum && (separated || std::any_of(cell.devices.begin(),cell.devices.end(),n7::local_short)) && (best.first || best.second)) {
        auto orders=n7::island_orders(cell,false,config.deadline);
        orders.insert(orders.begin(),layout);
        orders.insert(orders.begin(),primary);
        auto clean=[&]{return finished() || Config::Clock::now()>=config.deadline;};
        auto probe_contacts = [&](Placement order) {
            if (try_layout(order,true)) return;
            for (int track : {4,6}) {
                const auto stripe=row_columns(track==4 ? order.n : order.p);
                for (const auto& [col,contact]:stripe) {
                    if (col%2 || contact=="VDD" || contact=="VSS") continue;
                    auto candidate=order;
                    candidate.inner_access_col=col;
                    candidate.inner_access_track=track;
                    if (try_layout(candidate,true)) return;
                }
            }
        };
        auto search_contacts = [&]() {
            auto contact_orders=n7::island_orders(cell,true,config.deadline);
            contact_orders.insert(contact_orders.begin(),orders.begin(),orders.end());
            for (auto order:contact_orders) {
                if (clean()) break;
                order.inner_access_col=-1;
                order.flexible_contacts=true;
                order.plan_contacts=true;
                for (int guards=0;guards<=1 && !clean();++guards) {
                    if (guards) {
                        for (auto* row:{&order.n,&order.p}) for (auto& d:*row) d.x+=2;
                        order.width+=2;
                        order.extra_routing_site=true;
                    }
                    order.md_bridge=-1;
                    if (try_layout(order,true)) break;
                    const auto n=row_columns(order.n),p=row_columns(order.p);
                    for (const auto& [col,sd]:n) {
                        if (col%2 || !p.count(col) || p.at(col)!=sd ||
                            sd=="VSS" || sd=="VDD") continue;
                        order.md_bridge=col;
                        if (try_layout(order,true)) break;
                    }
                }
            }
            if (clean()) return;
            for (auto order:contact_orders) {
                if (clean()) break;
                order.m2_jumps=true;order.plan_contacts=true;order.flexible_contacts=true;
                order.inner_access_col=-1;
                for (auto* row:{&order.n,&order.p}) for (auto& d:*row) d.x+=2;
                order.width+=2;order.extra_routing_site=true;
                if (n7::long_od_gaps(order)) continue;
                for (int track:{2,8,4,6}) {
                    order.jump_track=track;
                    if (try_layout(order,true)) break;
                }
            }
        };
        for (bool jumps : {false,true}) {
            if (clean()) break;
            if (jumps) {
                search_contacts();
                if (clean()) break;
            }
            for (auto order : orders) {
                order.m2_jumps=jumps;
                order.flexible_contacts=true;
                if (try_layout(order,true)) break;
                // Guard sites add clearance to fixed boundary cuts.
                for (auto* row : {&order.n,&order.p})
                    for (auto& device : *row) device.x+=2;
                order.width+=2;
                order.extra_routing_site=true;
                probe_contacts(order);
                if (clean()) break;
                // Split one shared diffusion when its extra PODE columns free
                // an M1 track or space the required M0 cuts farther apart.
                std::set<int> seams;
                for (const auto& d:order.n) seams.insert(d.x);
                for (auto seam:seams) {
                    if (seam==*seams.begin()) continue;
                    auto expanded=order;
                    for (auto* row : {&expanded.n,&expanded.p})
                        for (auto& device : *row) if (device.x>=seam) device.x+=4;
                    expanded.width+=4;
                    if (try_layout(expanded,true)) break;
                }
                if (clean()) break;
            }
            if (clean()) break;
        }
    }
    // Leave time to check printed alternatives when the last width sweep
    // already has a connected incumbent. Keep the original hard deadline.
    auto sweep_end=config.deadline;
    const auto now=Config::Clock::now();
    if (verified_geometry && !feasible.empty() && sweep_end!=Config::Clock::time_point::max() && now<sweep_end)
        sweep_end-=std::min<Config::Clock::duration>((sweep_end-now)/10,std::chrono::seconds(1));
    if (!probe_minimum && now<sweep_end) search_widths(cell,n7::width(layout),feasible,evaluate,sweep_end);
    else std::cout<<"H240 diffusion width lower bound: "<<lower_bound/2<<" nm\n";
    for (auto& [w,patterns]:family_fallbacks) {
        if (!feasible.empty() && w>feasible.begin()->first) break;
        bool already_routed=feasible.count(w);
        auto target=already_routed ? metal_cost(feasible.at(w).begin()->second.routes,w)
                                   : std::make_pair(std::numeric_limits<int>::max(),std::numeric_limits<int>::max());
        for (auto& [cost,option]:patterns) {
            if (Config::Clock::now()>=sweep_end || (already_routed && cost>=target)) break;
            auto& p=option.placement;
            const auto& nets=option.routes;
            n7::GateSites md;
            for (const auto& net:nets) for (const auto& pt:net.terminals)
                if (!(pt.col%2)) md.emplace_back(pt.col,pt.y/18);
            std::sort(md.begin(),md.end());
            md.erase(std::unique(md.begin(),md.end()),md.end());
            if (!n7::try_md_family(n7::GateContext(p,config.library_neighbors),n7::routed_gates(nets),md,p)) continue;
            if (!n7::printable_single_devices(p,nets)) continue;
            auto score=n7::escape_score(nets,w);
            if (!score[1]) score=n7::m1_pin_score(nets,p.m2_jumps);
            remember_route(feasible,p,nets,score);
        }
    }
    if (feasible.empty()) throw std::runtime_error("H240 search found no connected placement with legal cuts");
    bool selected=false;
    size_t checked=0;
    for (auto& [w,choices]:feasible) {
        std::cout<<"H240 viable width: "<<w/2<<" nm, "<<choices.size()<<" ranked choices\n";
        for (auto& [score,candidate]:choices) {
            auto& p=candidate.placement;
            if (score[1]==1) p.metal_style=H240MetalStyle::TrackAligned;
            if (!selected) {
                if (p.m2_jumps && n7::TopMetal(candidate.routes,w).bars.size()==1)
                    p.metal_style=H240MetalStyle::TrackAligned;
                // The access score estimates routability. Keep searching in rank
                // order if this placement and its wires fail the printed checks.
                if (verified_geometry) {
                    if (checked && Config::Clock::now()>=config.deadline)
                        throw std::runtime_error("single-row physical access check budget expired");
                    ++checked;
                    auto g=n7::single_row_geometry(cell,p,candidate.routes);
                    if (!g) continue;
                    *verified_geometry=std::move(*g);
                    std::cout<<"H240 verified single row: "<<w/n7::pitch<<" CPP, rank="<<checked<<'\n';
                }
                layout=p;routes=candidate.routes;access=score;
                selected=true;
            }
            if (alternatives) alternatives->push_back(candidate);
        }
    }
    if (!selected) throw std::runtime_error("single-row route failed physical access checks");
    if (layout.m2_jumps) std::cout<<"H240 M2 access probe: "<<access[0]<<" inaccessible pin orientations, "
        <<access[2]<<" with one entry; "<<evaluated_jumpers<<" fully routed candidates evaluated\n";
    std::cout << "H240 footprint: " << n7::width(layout)/2 << " nm, contact and cut prechecks passed" << '\n';
    if (layout.inner_access_col>=0)
        std::cout << "H240 inner diffusion contact: column " << layout.inner_access_col
                  << ", track " << layout.inner_access_track << '\n';
    return routes;
}
} // namespace stdgen
