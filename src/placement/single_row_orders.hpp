#pragma once
#include "core.hpp"

namespace stdgen::placement {
std::vector<Placement> single_row_portfolio(const Cell&,const Placement& packed,const std::vector<Placement>& blocks);
}
