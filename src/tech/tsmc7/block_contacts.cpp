#include "tech/tsmc7/block_contacts.hpp"
#include "tech/tsmc7/grid.hpp"
#include "tech/tsmc7/row_rules.hpp"
#include <z3++.h>
#include <stdexcept>
#include <set>

namespace stdgen::n7 {
bool block_contacts_feasible(const std::vector<DiffusionGroup>& groups,
                             std::chrono::steady_clock::time_point deadline) {
    using Site=std::pair<int,int>;
    std::map<std::string,int> nets;
    std::set<std::string> outer[2];
    int first=0,last=-1;
    for (const auto& g:groups) {
        if (g.sites.empty()) return false;
        nets.try_emplace(g.net,int(nets.size()+1));
        for (auto [col,t]:g.sites) {
            first=last<0 ? col : std::min(first,col);
            last=std::max(last,col);
            if (t==2 || t==8) outer[t==8].insert(g.net);
        }
    }
    // Constructive fast path: every group can use its outer track, with no cuts.
    if (outer[0].size()<=1 && outer[1].size()<=1 &&
        std::all_of(groups.begin(),groups.end(),[](const auto& g) {
            return std::any_of(g.sites.begin(),g.sites.end(),[](Site s){return s.second==2 || s.second==8;});
        })) return true;

    z3::context ctx;
    z3::solver solver(ctx);
    auto named=[](const char* prefix,int col,int t) {
        return std::string(prefix)+std::to_string(col)+"_"+std::to_string(t);
    };
    std::map<int,z3::expr> md;
    for (int col=first;col<=last;col+=2) {
        auto state=ctx.int_const(named("md",col,0).c_str());
        md.emplace(col,state);
        solver.add(state>=0 && state<=2);
        if (col==first) continue;
        auto prev=md.at(col-2);
        // An exterior site may mature the run at either end of the block.
        auto mature=col==first+2 ? ctx.bool_val(true) : prev==md.at(col-4);
        for (int a=0;a<3;++a) for (int b=0;b<3;++b) {
            if (md_step_errors(a,b,false))
                solver.add(z3::implies(prev==a && state==b,
                    md_step_errors(a,b,true) ? ctx.bool_val(false) : mature));
        }
    }
    std::map<Site,z3::expr> pieces,cuts;
    for (int t:{2,4,6,8}) for (int col=first;col<=last;++col) {
        auto piece=ctx.int_const(named("owner",col,t).c_str());
        auto cut=ctx.bool_const(named("cut",col,t).c_str());
        pieces.emplace(Site{col,t},piece);
        cuts.emplace(Site{col,t},cut);
        if (col>first) solver.add(z3::implies(!cut && !cuts.at({col-1,t}),piece==pieces.at({col-1,t})));
    }
    for (int t:{2,4}) for (int col=first;col<=last;++col) {
        auto a=cuts.at({col,t}),b=cuts.at({col,t+4});
        for (int k=col-1;k>=first && !cm0_pair_ok(x(col)-x(k),false);--k) {
            auto u=cuts.at({k,t}),v=cuts.at({k,t+4});
            bool exception=m0_mask(t)==256 && cm0_pair_ok(x(col)-x(k),true);
            solver.add(z3::implies((a||b) && (u||v),exception ? a&&b&&u&&v : ctx.bool_val(false)));
        }
    }
    for (const auto& g:groups) {
        z3::expr_vector choices(ctx);
        for (auto [col,t]:g.sites) {
            auto ok=!cuts.at({col,t}) && pieces.at({col,t})==nets.at(g.net);
            if (t==4 || t==6) ok=ok && md.at(col)==(t==4 ? 1 : 2);
            choices.push_back(ok);
        }
        solver.add(z3::mk_or(choices));
    }
    auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
    if (ms<=0) throw ContactCheckInconclusive("local MD/CM0 check deadline expired");
    if (deadline!=std::chrono::steady_clock::time_point::max()) solver.set("timeout",unsigned(std::min<std::int64_t>(ms,UINT32_MAX)));
    auto result=solver.check();
    if (result==z3::unknown) throw ContactCheckInconclusive("local MD/CM0 check inconclusive: "+solver.reason_unknown());
    return result==z3::sat;
}
}
