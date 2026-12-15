#pragma once
#include "tech/tsmc7/multirow.hpp"
#include <map>
#include <tuple>

namespace stdgen::n7 {
// Track rectangles use half-nanometres. The writer emits an overlapping
// minimum-area pad per grid point on upper metals. Count the union on
// each axis, otherwise long runs are charged for every overlapping pad.
struct WiringSpan {
    long long m1=0,upper=0;
    long long cost() const { return m1+2*upper; }
};
inline WiringSpan wiring_span(const RowGeometry& geometry) {
    std::map<std::tuple<int,int,int>,std::vector<std::pair<int,int>>> tracks;
    for (const auto& b:geometry.boxes) {
        if (b.layer<31 || b.layer>35) continue;
        if (b.layer%2) tracks[{b.layer,b.left,b.right}].emplace_back(b.bottom,b.top);
        else tracks[{b.layer,b.bottom,b.top}].emplace_back(b.left,b.right);
    }
    WiringSpan span;
    for (auto& [axis,segments]:tracks) {
        std::sort(segments.begin(),segments.end());
        int end=segments.front().first;
        for (auto [lo,hi]:segments) if (hi>end) {
            (std::get<0>(axis)==31 ? span.m1:span.upper)+=hi-std::max(end,lo);
            end=hi;
        }
    }
    return span;
}
} // namespace stdgen::n7
