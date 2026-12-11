#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/channel.hpp"
#include "tech/tsmc7/single_row_geometry.hpp"
#include "tech/tsmc7/cuts.hpp"
#include "tech/tsmc7/gate_coloring.hpp"
#include "tech/tsmc7/access.hpp"
#include "tech/tsmc7/pin_access.hpp"
#include <chrono>
#include <random>
#include <iostream>
#include "tech/tsmc7/dual_trails.hpp"

namespace stdgen::n7 {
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
    const auto first=cfg.seconds ? start+(cfg.deadline-start)/2 : cfg.deadline;
    auto end=std::min(first,start+std::chrono::seconds(initial_seconds));
    const auto refinement_end=std::min(cfg.deadline,start+std::chrono::seconds(refine_seconds));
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
        auto nets=route_channel(p,channel_contacts(cell,p),std::min<long>(ms,6000),&conflicts,-1,nullptr,printable_single_devices);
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
