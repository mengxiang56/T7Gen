#pragma once
#include "core.hpp"

namespace stdgen::n7 {
// Append a single-row block. With no prescribed gap, inspect the nearest
// oriented diffusion on each band, including devices before a one-sided block.
void append_block(Placement& prefix,const Placement& block,bool mirror,std::optional<int> gap={});

// Independent contractions of empty gate sites, in pre-routing coordinates.
// Each option keeps both bands in order and passes the printed OD budget on every row.
std::vector<Placement> compact_diffusion_seams(const Placement&,int rows,bool fixed_width);
}
