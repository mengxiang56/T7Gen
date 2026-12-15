#pragma once
#include "core.hpp"
#include <set>

namespace stdgen::placement {
using BlockAlternatives = std::vector<std::vector<Placement>>;
using PackingKey = std::vector<int>;

struct PackedCandidate {
    Placement layout;
    PackingKey key;
    int breaks, od_islands, common_gates, md_bridges, crossing, cut_peak, high_run, branches;
    long long fanout_cost;
    bool route_inputs, double_mp;
    int contact_demand=0;
};

// One deterministic annealing budget per row assignment. Previously submitted
// keys also exclude the simultaneous horizontal mirror on a later visit.
std::vector<PackedCandidate> sa_candidates(const Cell&, const BlockAlternatives&,
        const std::vector<int>& rows, const Config&, const PlacementFeedback&,
        unsigned seed, unsigned quota, const std::set<PackingKey>& submitted,bool fanout=false,bool first_stripe=false,
        bool fixed_pair=false,bool repacking=false);
std::vector<Placement> diffusion_phases(const Placement& packed,unsigned seed,unsigned count);
std::vector<Placement> sa_layouts(const Cell&, const BlockAlternatives&,
        const std::vector<int>& rows, const Config&, const PlacementFeedback&,
        unsigned order_limit, std::set<PackingKey>& submitted,bool fanout_first=false,unsigned visit=0);

std::optional<Placement> route_width_cohort(std::vector<std::vector<Placement>>& assignments,
                                            const PlacementFeedback& feedback);
}
