#pragma once
#include "core.hpp"

namespace stdgen::placement {
// Construct independent N/P trails from the whole transistor multigraph.
std::vector<Placement> row_trail_candidates(const Cell&,const Config&,const PlacementFeedback*);
}
