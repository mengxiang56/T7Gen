#pragma once

#include "core.hpp"

namespace t7gen::placement {
bool is_supply(const std::string&);
std::vector<std::string> net_order(const Cell&);
}
