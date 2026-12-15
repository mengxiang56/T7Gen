#pragma once
#include "placement/producer_schedule.hpp"

namespace stdgen::placement {
// Assign entire non-rail diffusion components to two-row subproblems.
// Each crossing net becomes a temporary port on both sides of the cut.
std::vector<Cell> split_tile_cells(const Cell&,int count,unsigned seed,const PlacementFeedback&,
                                   bool hierarchical=false);

// Independently place and route each pair, then submit complete assemblies
// and provisional route trees to the normal whole-cell checks.
void partition_tiles(const Cell&,const Config&,const PlacementFeedback&,const Publish&);
std::vector<Placement> inset_tiles(const Placement&,int rows,int width,size_t limit,
                                   Config::Clock::time_point deadline);
}
