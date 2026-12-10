#pragma once
#include "core.hpp"
#include <z3++.h>

namespace stdgen::placement {
using DeviceGroups = std::vector<std::vector<size_t>>;
DeviceGroups components_for_h240(const Cell& cell,int rows=2);
z3::expr crossing_terminals(const Cell& cell, const std::vector<size_t>& group_of,
                            const std::vector<z3::expr>& rows, int nrows);
}
