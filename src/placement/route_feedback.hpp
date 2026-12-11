#pragma once
#include "core.hpp"
#include <memory>

namespace stdgen::n7 {struct RowRouteInputs;}

namespace stdgen::placement {

// Columns are on the router's half-CPP grid. Track numbers are global,
// including the mirror of each odd row. Names are electrical identities.
struct ConflictSite {
    std::string net;
    std::optional<size_t> group; // empty on an interior cut witness
    int col,track,layer;
    bool sealed;
    std::vector<std::string> blockers;
};
struct RouteConflict {
    size_t missing=0;
    std::vector<ConflictSite> sites;
    size_t inherited=0;
};

// Propose same-width device arrangements around the observed conflict.
struct RepairCandidate {
    Placement placement;
    std::shared_ptr<const n7::RowRouteInputs> inputs;
    std::pair<int,int> demand;
};
void trace_conflict(const RouteConflict&,unsigned trial);
std::vector<Placement> repair_placements(const Placement&,const RouteConflict&,size_t limit,
                                         std::chrono::steady_clock::time_point end=std::chrono::steady_clock::time_point::max());
}
