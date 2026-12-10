#pragma once
#include "routing/detail.hpp"

namespace stdgen::routing_detail {
std::vector<Placement> contact_variants(const Placement&);
bool single_row_trunks(const Placement&,const std::vector<Job>&,
                       const std::function<bool(Placement,std::vector<NetRoute>)>&);
// Fix electrically equivalent terminal sites jointly, before allocating M1.
void single_row_contacts(const std::vector<Job>&,const Placement&,
                         const std::function<bool(const std::vector<Job>&)>&,unsigned quota=8);
}
