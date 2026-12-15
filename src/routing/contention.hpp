#pragma once
#include "tech/tsmc7/multirow.hpp"

namespace stdgen::n7 {
// Price contention on independent first-round trees. An incomplete
// forecast leaves the caller's normal screening budget intact.
std::optional<std::chrono::milliseconds> contention_budget(
    const Placement&,const Config&,const RowRouteInputs&,Config::Clock::time_point,
    const std::atomic<bool>* cancel);
}
