#pragma once
#include "tech/tsmc7/single_row_geometry.hpp"

namespace stdgen {
std::optional<n7::RowGeometry> route_single_row_blocks(const Cell&,const Config&,const std::vector<Placement>&,
                                                      Placement&,std::vector<NetRoute>&);
}
