#pragma once
#include "tech/tsmc7/multirow.hpp"
namespace stdgen::n7 {
std::optional<RowGeometry> legalize_single_row_stems(const RowGeometry&,const Cell&,int width,const std::vector<NetRoute>& routes);
std::optional<RowGeometry> single_row_geometry(const Cell&,const Placement&,const std::vector<NetRoute>&);
}
