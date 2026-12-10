#pragma once
#include "core.hpp"

namespace stdgen::placement {
// Ranked physical row indices, one per block in the caller's original order.
std::vector<std::vector<int>> ranked_row_assignments(const std::vector<Placement>& blocks,
                                                      int nrows,const PlacementFeedback* feedback);
}
