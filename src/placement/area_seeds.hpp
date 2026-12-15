#pragma once

#include "placement/h240_blocks.hpp"

namespace stdgen::placement {
// Optional starts for two-row SA. The groups must be the shape library's
// partition of cell.devices, in order. No assignment is a hard constraint.
std::vector<std::vector<int>> diffusion_assignments(const Cell&,const DeviceGroups&,
                                                     const PlacementFeedback&);
}
