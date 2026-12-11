#pragma once
#include "core.hpp"

namespace stdgen::placement {
void separate_pode_ends(Placement&);
std::vector<Placement> single_row_portfolio(const Cell&,const Placement& packed,const std::vector<Placement>& blocks,
                                            const PlacementFeedback* feedback=nullptr);
}
