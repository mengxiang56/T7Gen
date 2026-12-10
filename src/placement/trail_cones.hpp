#pragma once
#include "core.hpp"

namespace stdgen::placement {
// Disjoint local neighborhoods of structurally equivalent signal ports.
// A negative index denotes shared logic or a device outside those cones.
std::vector<int> repeated_port_cones(const Cell&);
}
