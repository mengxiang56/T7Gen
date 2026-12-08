#pragma once

#include "core.hpp"

namespace stdgen::placement {
bool is_supply(const std::string&);
std::vector<std::string> net_order(const Cell&);
}
