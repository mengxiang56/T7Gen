#pragma once
#include <algorithm>
#include <cstddef>

namespace stdgen::routing_detail {
// These are graph costs, not nanometres. A VIA1 transition consists
// of two edges through a cut. Do not penalize VIA0 taps or pin stems.
inline int upper_edge_cost(int a,int b,bool internal) {
    if (a==5 && b==5) return 6;
    if (a==4 || b==4) return 10;
    return internal && a==3 && b==3 ? 2:0;
}

// The search also uses this value as a roulette weight. Keep it positive
// even when every seed is empty. Only a complete, legal forest reaches 2.
inline double forest_fitness(std::size_t total,std::size_t connected,long long cost,
                             int landing_errors,std::size_t outstanding=0) {
    if (!total) return 0;
    const double n=total;
    if (connected==total) {
        if (landing_errors) return 2-std::min(0.125,1/n)*landing_errors/(1.0+landing_errors);
        return 2+1/(1.0+cost);
    }
    // A net is worth 2/n. Cap the tie-break at 1/n, keeping it strictly
    // decreasing in wire cost and preserving ordinary long-tree weights.
    if (outstanding)
        return (2*connected+1/(outstanding+1.0+double(cost)/(1.0+cost)))/n;
    return 2.0*connected/n+1/std::max(1.0+cost,n+0.5*cost);
}
} // namespace stdgen::routing_detail
