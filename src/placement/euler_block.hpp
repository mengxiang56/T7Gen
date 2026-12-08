#pragma once
#include "core.hpp"

namespace stdgen::placement {
std::vector<Placement> euler_candidates(const Cell& part,const Cell& whole,const Config& config,
                                        std::chrono::steady_clock::time_point deadline);
}
