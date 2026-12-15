#pragma once
#include "core.hpp"
#include <atomic>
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
    int weight=0; // optional terminal pressure from a complete route
};
struct RouteConflict {
    size_t missing=0;
    std::vector<ConflictSite> sites;
    size_t inherited=0;
    // Only filled for snapshot capture. A short wall budget can expire
    // while testing the donors, before any population slot starts.
    std::vector<size_t> donor_indices{};
    bool donor_deadline=false;
};

// Propose same-width device arrangements around the observed conflict.
struct RepairCandidate {
    Placement placement;
    std::shared_ptr<const n7::RowRouteInputs> inputs;
    std::pair<int,int> demand;
};
void trace_conflict(const RouteConflict&,unsigned trial);
// Compare M0 landing groups only for the same open networks and contact
// group counts. Sealed groups are compared as sets, never by job index.
bool fewer_sealed_groups(const RouteConflict&,const RouteConflict&);
void rank_repairs(const Cell&,const Config&,std::vector<RepairCandidate>&,
                  const std::vector<NetRoute>&,Config::Clock::time_point,const std::atomic<bool>*,unsigned);
std::vector<Placement> repair_placements(const Placement&,const RouteConflict&,size_t limit,
                                         std::chrono::steady_clock::time_point end=std::chrono::steady_clock::time_point::max());
}
