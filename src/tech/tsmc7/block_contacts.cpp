#include "tech/tsmc7/block_contacts.hpp"
#include "tech/tsmc7/grid.hpp"
#include "tech/tsmc7/row_rules.hpp"
#include <z3++.h>
#include <limits>
#include <stdexcept>
#include <set>

namespace stdgen::n7 {
bool block_contacts_feasible(const std::vector<DiffusionGroup>& groups,
                             std::chrono::steady_clock::time_point deadline) {
    using Site=std::pair<int,int>;
    std::map<std::string,int> nets;
    std::set<std::string> outer[2];
    int first=std::numeric_limits<int>::max(),last=std::numeric_limits<int>::min();
    for (const auto& g:groups) {
        if (g.sites.empty()) return false;
        nets.try_emplace(g.net,int(nets.size()+1));
        for (auto [col,t]:g.sites) {
            first=std::min(first,col);
            last=std::max(last,col);
            if (t==2 || t==8) outer[t==8].insert(g.net);
        }
    }
    // Constructive fast path: every group can use its outer track, with no cuts.
    if (outer[0].size()<=1 && outer[1].size()<=1 &&
        std::all_of(groups.begin(),groups.end(),[](const auto& g) {
            return std::any_of(g.sites.begin(),g.sites.end(),[](Site s){return s.second==2 || s.second==8;});
        })) return true;

    // Only equality matters for M0 owners. Finite bit vectors also keep
    // the contour and contact choices in the same propositional solver.
    static thread_local z3::context ctx;
    z3::solver solver(ctx,"QF_BV");
    unsigned owner_bits=1;
    for (size_t n=nets.size();n>1;n>>=1) ++owner_bits;
    auto named=[](const char* prefix,int col,int t) {
        return std::string(prefix)+std::to_string(col)+"_"+std::to_string(t);
    };
    std::map<int,z3::expr> md;
    const int md_first=first & ~1, md_last=(last+1) & ~1;
    for (int col=md_first;col<=md_last;col+=2) {
        auto state=ctx.bv_const(named("md",col,0).c_str(),2);
        md.emplace(col,state);
        solver.add(state!=3);
        if (col==md_first) continue;
        auto prev=md.at(col-2);
        // An exterior site may mature the run at either end of the block.
        auto mature=col==md_first+2 ? ctx.bool_val(true) : prev==md.at(col-4);
        for (int a=0;a<3;++a) for (int b=0;b<3;++b) {
            if (md_step_errors(a,b,false))
                solver.add(z3::implies(prev==a && state==b,
                    md_step_errors(a,b,true) ? ctx.bool_val(false) : mature));
        }
    }
    std::map<Site,z3::expr> pieces,cuts;
    for (int t:{2,4,6,8}) for (int col=md_first;col<=md_last;++col) {
        auto piece=ctx.bv_const(named("owner",col,t).c_str(),owner_bits);
        auto cut=ctx.bool_const(named("cut",col,t).c_str());
        pieces.emplace(Site{col,t},piece);
        cuts.emplace(Site{col,t},cut);
        if (col>md_first) solver.add(z3::implies(!cut && !cuts.at({col-1,t}),piece==pieces.at({col-1,t})));
    }
    for (int t:{2,4}) for (int col=md_first;col<=md_last;++col) {
        auto a=cuts.at({col,t}),b=cuts.at({col,t+4});
        for (int k=col-1;k>=md_first && !cm0_pair_ok(x(col)-x(k),false);--k) {
            auto u=cuts.at({k,t}),v=cuts.at({k,t+4});
            bool exception=m0_mask(t)==256 && cm0_pair_ok(x(col)-x(k),true);
            solver.add(z3::implies((a||b) && (u||v),exception ? a&&b&&u&&v : ctx.bool_val(false)));
        }
    }
    std::map<int,z3::expr_vector> by_gate;
    unsigned next_choice=0;
    for (const auto& g:groups) {
        z3::expr_vector choices(ctx);
        for (auto [col,t]:g.sites) {
            const int owner=nets.at(g.net);
            auto ok=!cuts.at({col,t}) && pieces.at({col,t})==owner;
            if (col%2) {
                // The even-rounded domain contains both neighbours of every
                // odd gate. Its first M0 step towards any VIA0 must use one.
                auto adjacent=[&](int x){return !cuts.at({x,t}) && pieces.at({x,t})==owner;};
                ok=ok && (adjacent(col-1) || adjacent(col+1));
            }
            auto chosen=ctx.bool_const(("site"+std::to_string(next_choice++)).c_str());
            if (t==4 || t==6) {
                int side=t==4 ? 1 : 2;
                if (col%2) {
                    ok=ok && md.at(col-1)!=side && md.at(col+1)!=side;
                    by_gate.try_emplace(col,ctx).first->second.push_back(chosen);
                } else ok=ok && md.at(col)==side;
            }
            solver.add(z3::implies(chosen,ok));
            choices.push_back(chosen);
        }
        solver.add(z3::mk_or(choices));
    }
    for (const auto& entry:by_gate) solver.add(z3::atmost(entry.second,1));
    auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
    if (ms<=0) throw ContactCheckInconclusive("local MD/CM0 check deadline expired");
    if (deadline!=std::chrono::steady_clock::time_point::max()) solver.set("timeout",unsigned(std::min<std::int64_t>(ms,UINT32_MAX)));
    auto result=solver.check();
    if (result==z3::unknown) throw ContactCheckInconclusive("local MD/CM0 check inconclusive: "+solver.reason_unknown());
    return result==z3::sat;
}
}
