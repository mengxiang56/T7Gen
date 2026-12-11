#pragma once
#include "core.hpp"
#include <z3++.h>
#include <iostream>
#include <future>
#include <stdexcept>

namespace stdgen::placement {
class PoolExhausted : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

inline void remaining(z3::optimize& opt, const PlacementFeedback* feedback) {
    if (!feedback || feedback->deadline==std::chrono::steady_clock::time_point::max()) return;
    auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(
        feedback->deadline-std::chrono::steady_clock::now()).count();
    if (ms<=0) throw PoolExhausted("layout search deadline expired");
    z3::params params(opt.ctx());
    params.set("timeout",static_cast<unsigned>(ms));
    opt.set(params);
}

// Keep the native objectives. Block decision variables, not auxiliary
// net bounds or the arbitrary slack in cell_width.
template<class Read>
Placement solve_pool(z3::optimize& opt,const z3::expr_vector& decisions,
                     const PlacementFeedback* feedback,Read read,
                     const std::function<void(const Placement&)>& on_reject={}) {
    int last_width=-1,at_width=0;
    for (;;) {
        remaining(opt,feedback);
        auto check=[&] {
            if (!feedback || !feedback->cancelled) return opt.check();
            if (feedback->cancelled()) throw PoolExhausted("placement cancelled");
            auto pending=std::async(std::launch::async,[&]{return opt.check();});
            while (pending.wait_for(std::chrono::milliseconds(10))!=std::future_status::ready)
                if (feedback->cancelled()) opt.ctx().interrupt();
            return pending.get();
        };
        auto status=check();
        if (status!=z3::sat)
            throw PoolExhausted(status==z3::unsat ? "placement pool exhausted" : "placement solver unknown/timeout");
        auto model=opt.get_model();
        auto p=read(model);
        if (!feedback || !feedback->try_route || feedback->try_route(p)) return p;
        if (on_reject) on_reject(p);
        z3::expr_vector differences(opt.ctx());
        for (auto d:decisions) differences.push_back(d!=model.eval(d,true));
        opt.add(z3::mk_or(differences));
        if (last_width!=p.width) {last_width=p.width;at_width=0;}
        ++at_width;
        std::cout<<"layout excluded width_columns="<<p.width<<" attempt_at_width="<<at_width<<std::endl;

    }
}
}
