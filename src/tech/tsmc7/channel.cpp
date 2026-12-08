#include "tech/tsmc7/channel.hpp"
#include "tech/tsmc7/cuts.hpp"
#include "tech/tsmc7/gate_coloring.hpp"
#include "tech/tsmc7/access.hpp"
#include "tech/tsmc7/pin_access.hpp"
#include <z3++.h>
#include <chrono>
#include <random>
#include <iostream>
#include "tech/tsmc7/dual_trails.hpp"

namespace stdgen::n7 {
namespace {
using Bits=std::vector<z3::expr>;
constexpr int m2_lanes=4, single_spine=4+m2_lanes;
struct Group {
    int lo,hi,anchor;
    Bits mode,spines;
    std::vector<Bits> taps;
};
}

// Horizontal M0 is a physical grating. Select cut positions, shared vertical
// M1 columns and contact tracks together so adjacent nets cannot silently join.
std::vector<NetRoute> route_channel(Placement& p,const std::vector<ChannelNet>& jobs,unsigned milliseconds,std::vector<int>* conflicts,int max_m2_nets,const std::pair<std::string,int>* anchor) {
    if (jobs.empty()) return {};
    auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(milliseconds);
    z3::context ctx;
    z3::solver sat(ctx,"QF_FD");
    sat.set("timeout",milliseconds);
    unsigned serial=0;
    auto bit=[&](){return ctx.bool_const(("b"+std::to_string(++serial)).c_str());};
    auto any=[&](const Bits& v){z3::expr_vector a(ctx);for (auto e:v) a.push_back(e);return z3::mk_or(a);};
    auto one=[&](const Bits& v,bool required) {
        z3::expr_vector a(ctx);for (auto e:v) a.push_back(e);
        if (v.size()>1) sat.add(z3::atmost(a,1));
        if (required) sat.add(z3::mk_or(a));
    };
    int last=last_column(p),bits=1;
    while ((1u<<bits)<=jobs.size()) ++bits;
    Bits cut[4],metal[4];
    for (int t=0;t<4;++t) {
        for (int c=0;c<=last;++c) {
            cut[t].push_back(bit());
            if (x(c)<216 || width(p)-x(c)<216) sat.add(!cut[t][c]);
            metal[t].push_back(ctx.bv_const(("w"+std::to_string(t)+"_"+std::to_string(c)).c_str(),bits));
            if (c) sat.add(z3::implies(!cut[t][c],metal[t][c]==metal[t][c-1]));
        }
    }
    for (int t=0;t<4;++t) for (int c=0;c<=last;++c)
        for (int k=1;k<=3 && c+k<=last;++k) for (int other:{t,(t+2)%4})
            sat.add(!cut[t][c] || !cut[other][c+k]);
    auto pad=[&](int net,int t,int c) {
        return !cut[t][c] && metal[t][c]==ctx.bv_val(net,bits);
    };
    auto extend=[&](int t,int a,int b) {
        z3::expr_vector terms(ctx);
        for (int c=std::min(a,b);c<=std::max(a,b);++c) terms.push_back(!cut[t][c]);
        return z3::mk_and(terms);
    };
    Bits inner[2];
    for (int r:{0,1}) for (int c=0;c<=last;c+=2) inner[r].push_back(bit());
    for (int i=0;i<=last/2;++i) {
        sat.add(!inner[0][i] || !inner[1][i]);
        for (int r:{0,1}) {
            if (i) sat.add(!inner[r][i] || !inner[1-r][i-1]);
            if (i && i<last/2) {
                sat.add(!inner[r][i] || inner[r][i-1] || inner[r][i+1]);
                sat.add(inner[r][i] || !inner[r][i-1] || !inner[r][i+1]);
            }
        }
    }
    std::map<std::pair<int,int>,Bits> landings;
    z3::expr_vector assumptions(ctx);
    std::map<unsigned,int> assumption_columns;
    std::vector<Group> groups;
    std::vector<Bits> columns(last+1);
    std::map<std::pair<int,int>,Bits> upper[m2_lanes];
    for (size_t j=0;j<jobs.size();++j) {
        const auto& job=jobs[j];
        int lo=last,hi=0;
        for (const auto& contacts:job.contacts) for (auto [c,t]:contacts) {lo=std::min(lo,c);hi=std::max(hi,c);}
        if (lo>hi) return {};
        Group g{lo,hi,(lo+hi)/2,{},{},{}};
        for (int m=0;m<=single_spine;++m) g.mode.push_back(bit());
        one(g.mode,true); // four M0 tracks, four M2 tracks, or one M1 column
        for (int t=0;t<4;++t) sat.add(z3::implies(g.mode[t],pad(j,t,g.anchor)));
        Bits valid;
        int left=std::max(0,lo-4),right=std::min(last,hi+4);
        const bool anchored=anchor && job.name==anchor->first;
        if (anchored) {
            if (anchor->second<0 || anchor->second>last || anchor->second%2) return {};
            left=std::min(left,anchor->second);right=std::max(right,anchor->second);
        }
        for (int c=0;c<=last;++c) {
            if ((c%2) || c<left || c>right) {g.spines.push_back(ctx.bool_val(false));continue;}
            auto spine=bit();
            g.spines.push_back(spine);columns[c].push_back(spine);valid.push_back(spine);
            for (int t=0;t<4;++t)
                sat.add(z3::implies(spine && g.mode[t],pad(j,t,c) && extend(t,c,g.anchor)));
            for (int u=0;u<m2_lanes;++u) {
                auto active=spine && g.mode[4+u];
                if (width(p)<368) sat.add(!active); // minimum area of a narrow M2 bar
                for (int k=std::min(c,g.anchor);k<=std::max(c,g.anchor);++k)
                    upper[u][{int(j),k}].push_back(active);
            }
        }
        if (anchored) sat.add(g.spines[anchor->second]);
        if (job.pin) sat.add(any(valid));
        z3::expr_vector v(ctx);for (auto e:valid) v.push_back(e);
        sat.add(z3::implies(g.mode[single_spine],z3::atmost(v,1) && any(valid)));
        for (const auto& contacts:job.contacts) {
            Bits taps;
            for (auto [col,track]:contacts) {
                int t=track/2-1;
                auto tap=bit();taps.push_back(tap);landings[{col,track}].push_back(tap);
                sat.add(z3::implies(tap,pad(j,t,col)));
                if (t==1 || t==2) {
                    auto& side=inner[t-1];
                    if (col%2) sat.add(z3::implies(tap,!side[col/2] && !side[col/2+1]));
                    else sat.add(z3::implies(tap,side[col/2]));
                }
                Bits access{g.mode[t] && extend(t,col,g.anchor)};
                for (int c=left+(left%2);c<=right;c+=2)
                    access.push_back(g.spines[c] && extend(t,col,c));
                sat.add(z3::implies(tap,any(access)));
            }
            if (conflicts && !contacts.empty()) {
                one(taps,false);
                auto active=bit();
                assumptions.push_back(active);
                assumption_columns.emplace(active.id(),contacts.front().first);
                sat.add(z3::implies(active,any(taps)));
            } else one(taps,true);
            g.taps.push_back(std::move(taps));
        }
        groups.push_back(std::move(g));
    }
    if (max_m2_nets>=0) {
        z3::expr_vector jumping(ctx);
        for (const auto& group:groups) {
            Bits modes(group.mode.begin()+4,group.mode.begin()+single_spine);
            jumping.push_back(any(modes));
        }
        if (int(jumping.size())>max_m2_nets) sat.add(z3::atmost(jumping,max_m2_nets));
    }
    for (auto& v:columns) one(v,false);
    for (auto& track:upper) {
        std::vector<std::vector<std::pair<int,z3::expr>>> at(last+1);
        for (auto& [key,v]:track) at[key.second].emplace_back(key.first,any(v));
        // Opposing same-mask M2 tips need 116 nm of space beyond their
        // two 40 nm end enclosures. 7 half-pitches span 199.5 nm.
        for (int c=0;c<=last;++c) for (auto& [j,a]:at[c])
            for (int k=c;k<=std::min(last,c+6);++k)
                for (auto& [i,b]:at[k]) if (i!=j) sat.add(!a || !b);
    }
    struct Hole {GateVia shape;z3::expr enabled,vg,color;int col,track;};
    std::vector<Hole> holes;
    GateContext surroundings(p);
    for (auto h:surroundings.rails) holes.push_back({h,ctx.bool_val(true),ctx.bool_val(true),bit(),-1,0});
    for (auto& [site,options]:landings) {
        auto [c,t]=site;
        holes.push_back({{x(c),y(t),16,16},any(options),bit(),bit(),c,t});
    }
    for (size_t i=0;i<holes.size();++i) for (size_t j=0;j<i;++j) {
        auto& a=holes[i];auto& b=holes[j];
        int dx=std::abs(a.shape.cx-b.shape.cx)-a.shape.hx-b.shape.hx;
        int dy=std::abs(a.shape.cy-b.shape.cy)-a.shape.hy-b.shape.hy;
        bool touches=dx<74 && dy<74 && (std::min(dx,dy)<21 || dx*dx+dy*dy<52*52);
        if (touches) sat.add(!a.enabled || !b.enabled);
        else if (vg_edge(a.shape,b.shape))
            sat.add(!a.enabled || !b.enabled || a.vg!=b.vg || a.color!=b.color);
    }
    // A matching pair of rail squares becomes a single tall contact at a
    // vertical seam. Reflections may require a different mask coloring.
    auto seam_check=[&](int seam,const std::vector<Hole>& other) {
        auto scenario=holes;
        for (auto h:other) {
            bool merged=false;
            if (h.col<0 && std::abs(h.shape.cy-seam)==34) {
                for (auto& a:scenario) if (a.col<0 && a.shape.cx==h.shape.cx &&
                        a.shape.cy+h.shape.cy==2*seam && a.shape.cy!=h.shape.cy) {
                    a.shape.cy=seam;a.shape.hy=54;merged=true;break;
                }
            }
            if (!merged) scenario.push_back(h);
        }
        for (auto& h:scenario) h.color=bit();
        std::sort(scenario.begin(),scenario.end(),[](const auto& a,const auto& b){return a.shape.cx<b.shape.cx;});
        for (size_t i=0;i<scenario.size();++i) for (size_t j=i+1;j<scenario.size();++j) {
            auto& a=scenario[i];auto& b=scenario[j];
            if (b.shape.cx-a.shape.cx>=258) break;
            if (vg_edge(a.shape,b.shape)) sat.add(!a.enabled || !b.enabled || !a.vg || !b.vg || a.color!=b.color);
        }
    };
    for (int seam:{0,height}) for (bool flip:{false,true}) {
        auto other=holes;
        for (auto& h:other) {
            h.shape.cy=2*seam-h.shape.cy;
            if (flip) h.shape.cx=width(p)-h.shape.cx;
        }
        seam_check(seam,other);
    }
    for (int attempt=0;attempt<10;++attempt) {
        auto left=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
        if (left<=0) return {};
        sat.set("timeout",static_cast<unsigned>(left));
        auto result=sat.check(assumptions);
        if (result!=z3::sat) {
            if (conflicts && result==z3::unsat) {
                auto core=sat.unsat_core();
                for (auto term:core) conflicts->push_back(assumption_columns.at(term.id()));
            }
            return {};
        }
        auto model=sat.get_model();
        auto on=[&](const z3::expr& e){return model.eval(e,true).is_true();};
        std::vector<NetRoute> routes;
        p.m2_jumps=false;p.narrow_m2_tracks=true;
        for (size_t j=0;j<jobs.size();++j) {
            const auto& g=groups[j];
            int m=0;while (!on(g.mode[m])) ++m;
            NetRoute n{jobs[j].name,{},{},{0,0,-1},true};
            auto pt=[](int c,int t,int z){return Point{28*c,18*t,z,c};};
            auto edge=[&](int c,int t,int z,int b,int u,int k){n.edges.emplace_back(pt(c,t,z),pt(b,u,k));};
            std::map<int,std::set<int>> branches;
            int backbone=m<4 ? 2*m+2 : 2*(m-4)+2;
            int left=last,right=0;
            for (size_t i=0;i<jobs[j].contacts.size();++i) {
                size_t a=0;while (!on(g.taps[i][a])) ++a;
                auto [c,t]=jobs[j].contacts[i][a];
                n.terminals.push_back(pt(c,t,0));edge(c,t,0,c,t,1);
                auto clear=[&](int b){for(int k=std::min(c,b);k<=std::max(c,b);++k) if(on(cut[t/2-1][k]))return false;return true;};
                if (m<4 && t==backbone && clear(g.anchor)) {left=std::min(left,c);right=std::max(right,c);continue;}
                int best=-1;
                for (int k=0;k<=last;k+=2) if(on(g.spines[k]) && clear(k) && (best<0 || std::abs(c-k)<std::abs(c-best))) best=k;
                if (best<0) throw std::logic_error("unconnected channel terminal");
                for (int x=std::min(c,best);x<std::max(c,best);++x) edge(x,t,1,x+1,t,1);
                branches[best].insert(t);
            }
            if (anchor && n.name==anchor->first) branches[anchor->second];
            if (jobs[j].pin && branches.empty())
                for(int k=0;k<=last;k+=2) if(on(g.spines[k])) {branches[k];break;}
            for (auto& [col,tracks]:branches) {
                if (m!=single_spine) {
                    left=std::min(left,col);right=std::max(right,col);
                    if (m<4) tracks.insert(backbone);
                    else {edge(col,backbone,3,col,backbone,4);edge(col,backbone,4,col,backbone,5);p.m2_jumps=true;}
                }
                for (int t:tracks) {edge(col,t,1,col,t,2);edge(col,t,2,col,t,3);}
                if (m>=4 && m<single_spine) tracks.insert(backbone);
                for (int t=*tracks.begin();t<*tracks.rbegin();t+=2) edge(col,t,3,col,t+2,3);
                if (jobs[j].pin && n.pin.z<0) n.pin=pt(col,*tracks.begin(),3);
            }
            if (m!=single_spine) for (int x=left;x<right;++x) edge(x,backbone,m<4 ? 1:5,x+1,backbone,m<4 ? 1:5);
            routes.push_back(std::move(n));
        }
        std::vector<const NetRoute*> owners;
        std::vector<GateVia> diffusion;
        for (const auto& n:routes) {
            owners.push_back(&n);
        }
        p.gate_vd_columns.clear();p.diffusion_vg_sites.clear();
        GateSites vg;
        Bits different;
        for (auto& h:holes) if (h.col>=0 && on(h.enabled)) {
            bool is_vg=on(h.vg);
            different.push_back(!h.enabled || (is_vg ? !h.vg : h.vg));
            if (is_vg) vg.emplace_back(h.col,h.track);
            else diffusion.push_back(h.shape);
            if (h.col%2 && !is_vg) p.gate_vd_columns.push_back(h.col);
            if (!(h.col%2) && is_vg) p.diffusion_vg_sites.emplace_back(h.col,h.track);
        }
        // Add the full tap-neighbor graph lazily if the selected via
        // families fail at a tap phase rather than constructing every
        // phase for every layout rejected by lower-metal routing.
        if (!surroundings.valid(vg)) {
            for (int seam:{0,height}) for(int cx=-pitch;cx<=width(p);cx+=pitch) {
                int cy=seam==0 ? -34 : height+34;
                std::vector<GateVia> candidate=surroundings.rails;
                for(auto [c,t]:vg) candidate.push_back({x(c),y(t),16,16});
                std::vector<Hole> tap;
                for(int xx:{cx,cx+pitch}) {
                    GateVia via{xx,cy,20,20};bool joined=false;
                    for(auto& h:candidate) if(h.hx==20 && h.cx==xx && h.cy+cy==2*seam && h.cy!=cy) {
                        h.cy=seam;h.hy=54;joined=true;break;
                    }
                    if(!joined)candidate.push_back(via);
                    tap.push_back({via,ctx.bool_val(true),ctx.bool_val(true),bit(),-1,0});
                }
                if(!vg_bipartite(candidate)) seam_check(seam,tap);
            }
        } else if (vg_bipartite(diffusion) &&
            !contact_window(owners,last,p.md_bridge).conflicts && contacts_clear(p,routes) &&
            !plan_cuts(owners,width(p),true).violations) return routes;
        sat.add(any(different));
    }
    return {};
}
// Expand a boundary named in an unsatisfiable contact core. A new OD
// break needs two PODEs; an existing gap needs just one more site.
static void move_suffix(Placement& p,int x,int amount) {
    for (auto* row:{&p.n,&p.p}) for (auto& d:*row) if (d.x>=x) d.x+=amount;
    p.width+=amount;
}

bool search_channel(const Cell& cell,const Config& cfg,Placement& result,std::vector<NetRoute>& routes,std::vector<std::string>* steps,int initial_seconds,int refine_seconds) {
    const int bound=diffusion_lower_bound(cell);
    using Clock=std::chrono::steady_clock;
    const auto start=Clock::now();
    // Leave time for the existing router if the channel model finds nothing.
    // Once connected, use the remaining budget to try narrower placements.
    auto end=start+std::chrono::seconds(initial_seconds);
    const auto refinement_end=start+std::chrono::seconds(refine_seconds);
    const auto bases=dual_trails(cell);
    if (bases.empty()) return false;
    int best=std::numeric_limits<int>::max();
    int tested=0;
    auto probe=[&](Placement& p,std::vector<int>& conflicts) {
        if (width(p)>=best || long_od_gaps(p) || !supply_gates_connected(p)) return false;
        const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(end-Clock::now()).count();
        if (ms<=0) return false;
        ++tested;
        p.plan_contacts=true;p.flexible_contacts=true;
        auto nets=route_channel(p,channel_contacts(cell,p,cfg),std::min<long>(ms,6000),&conflicts);
        if (nets.empty()) return false;
        best=width(p);result=p;routes=std::move(nets);
        end=refinement_end;
        if (steps) {
            auto id="step-"+std::to_string(tested);
            write_n7(cfg.output.string()+cell.name+"."+id+".gds2",cell,result,routes);
            steps->push_back(std::to_string(best/pitch)+" "+id+" "+
                             std::to_string(TopMetal(routes,width(p)).bars.size())+"\n");
        }
        std::cout<<"H240 connected channel: "<<best/2<<" nm, layout "<<tested<<std::endl;
        return true;
    };
    std::cout<<"H240 paired trail cover: "<<bound/2<<" nm lower bound, "<<bases.size()<<" orders"<<std::endl;
    for (size_t trial=0;trial<bases.size() && Clock::now()<end;++trial) {
        auto p=bases[trial];
        std::mt19937 rng(trial+3);
        for (int round=0;round<55 && width(p)<best && Clock::now()<end;++round) {
            std::vector<int> conflicts;
            if (probe(p,conflicts)) {
                // Try undoing each expansion without disturbing the original
                // source/drain sharing or dropping a boundary PODE.
                for (int j=int(p.n.size());j>=0 && Clock::now()<end;--j) {
                    for (;;) {
                        const auto& base=bases[trial];
                        int at=j==int(p.n.size()) ? p.width : p.n[j].x;
                        int orig=j==int(p.n.size()) ? base.width : base.n[j].x;
                        int gap=at-(j ? p.n[j-1].x+2 : 0);
                        int least=orig-(j ? base.n[j-1].x+2 : 0);
                        if (gap<=least) break;
                        int step=j && j<int(p.n.size()) && gap==4 && !least ? 4 : 2;
                        auto compact=p;move_suffix(compact,at,-step);
                        std::vector<int> unused;
                        if (!probe(compact,unused)) break;
                        p=std::move(compact);
                    }
                }
                break;
            }
            int next=-1,increment=0;unsigned total=0;
            for (size_t j=0;j<=p.n.size();++j) {
                int at=j==p.n.size() ? p.width : p.n[j].x;
                int gap=at-(j ? p.n[j-1].x+2 : 0);
                const bool boundary=j==0 || j==p.n.size();
                if (gap>=(boundary ? 2:8)) continue;
                unsigned weight=1;
                for (int c:conflicts) {
                    int near=std::max(0,7-std::abs(at-c));
                    weight+=near*near;
                }
                if (!gap) weight*=2;
                total+=weight;
                if (rng()%total<weight) {next=at;increment=gap || boundary ? 2 : 4;}
            }
            if (next<0) break;
            move_suffix(p,next,increment);
        }
        if (best==bound) break;
    }
    std::cout<<"H240 channel search evaluated "<<tested<<" placements"<<std::endl;
    return !routes.empty();
}

}
