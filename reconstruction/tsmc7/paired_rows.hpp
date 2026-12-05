#pragma once
#include "../core.hpp"

namespace stdgen::n7 {
// Optional two-row seeds for complementary logic cones with inverter loads.
// The inputs are the diffusion components computed from this netlist.
std::vector<Placement> aligned_row_seeds(const std::vector<Placement>& blocks,int width_columns);
}
