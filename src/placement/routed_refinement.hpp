#pragma once
#include "core.hpp"

namespace stdgen::placement {
// True if every electrical device is a bank of parallel fingers
// with multiple copies in each of at least two rows.
bool distributed_parallel_banks(const Placement&);
using PublishRoute=std::function<void(const Placement&,const std::vector<NetRoute>&,unsigned)>;
// Called only after all producers and layout workers have joined.
// The publisher owns the incumbent and all printed acceptance checks.
void refine_routed(const Cell&,const Config&,const PlacementFeedback&,
                   const std::optional<Placement>&,unsigned,const PublishRoute&);
}
