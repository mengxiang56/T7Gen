#pragma once
#include "core.hpp"

namespace stdgen::placement {
// Each producer owns its frontier and publishes width-ranked batches.
// The consumer exclusively owns all routing callbacks.
using Publish=std::function<void(std::vector<Placement>)>;
using Producer=std::function<void(const PlacementFeedback&,const Publish&)>;
using Contract=std::function<std::vector<Placement>(const Placement&,int,size_t,Config::Clock::time_point)>;
std::optional<Placement> service_producers(const PlacementFeedback&,const std::vector<Producer>&,
                                           const Contract& contract={});
}
