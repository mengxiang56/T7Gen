#pragma once
#include "core.hpp"

namespace stdgen::placement {
// Cover two rows with synchronized walks through paired N/P diffusion endpoints.
std::vector<Placement> paired_trail_candidates(const Cell&,const Config&,const PlacementFeedback&,unsigned);
// Construct independent N/P trails from the whole transistor multigraph.
std::vector<Placement> row_trail_candidates(const Cell&,const Config&,const PlacementFeedback*);
// Synchronized N/P walks through repeated private series chains.
std::vector<Placement> stack_trail_candidates(const Cell&,const Config&,const PlacementFeedback&);
}
