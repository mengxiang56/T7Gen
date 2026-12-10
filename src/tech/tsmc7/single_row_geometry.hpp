#pragma once
#include "tech/tsmc7/multirow.hpp"
namespace stdgen::n7 {
bool printed_single_devices_ok(RowGeometry&,const Placement&,const std::vector<NetRoute>&,std::string& failure);
bool printable_single_devices(const Placement&,const std::vector<NetRoute>&);
std::optional<RowGeometry> legalize_single_row_stems(const RowGeometry&,const Cell&,int width,const std::vector<NetRoute>& routes);
std::optional<RowGeometry> single_row_geometry(const Cell&,const Placement&,const std::vector<NetRoute>&);
}
