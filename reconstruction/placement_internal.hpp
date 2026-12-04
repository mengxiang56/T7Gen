#pragma once

#include "core.hpp"

namespace stdgen::placement {
bool is_supply(const std::string&);
Placement solve_local(const Cell&, bool dump_smt);
}
