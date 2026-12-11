#pragma once

#include "core.hpp"

namespace stdgen::placement {
std::vector<Placement> local_candidates(const Cell& part,const Cell& whole,const Config&,
                                        const PlacementFeedback* feedback=nullptr,size_t block_index=0,Placement* compact_order=nullptr);
Placement solve_single_block(const Cell&, const Cell* whole_cell = nullptr, const PlacementFeedback* feedback = nullptr, bool enumerate = false,
                             bool check_block_contacts = false,size_t block_index = 0,Placement* compact_order=nullptr);
}
