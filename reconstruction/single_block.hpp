#pragma once

#include "core.hpp"
#include <z3++.h>

namespace stdgen::placement {
// Build and solve the one-row, device-level optimization problem. A caller can
// inspect or export the hard assertions just before the optimizer runs.
using ModelObserver = void (*)(z3::optimize&);
Placement solve_single_block(const Cell&, ModelObserver, const Cell* whole_cell = nullptr, const PlacementFeedback* feedback = nullptr, bool enumerate = false,
                             const Config* block_config = nullptr,size_t block_index = 0);
}
