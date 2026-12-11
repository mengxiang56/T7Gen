#pragma once
#include "core.hpp"

namespace stdgen::placement {
std::vector<Placement> euler_candidates(const Cell& part,const Cell& whole,
                                        std::chrono::steady_clock::time_point deadline,size_t block=0,const PlacementFeedback* feedback=nullptr);
}
