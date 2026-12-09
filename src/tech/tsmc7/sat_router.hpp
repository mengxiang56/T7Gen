#pragma once
#include <atomic>
#include "tech/tsmc7/cuts.hpp"
#include "tech/tsmc7/gate_coloring.hpp"
#include <array>

namespace stdgen::n7 {
// Physical units are half nanometres. Node identities belong to this grid only.
struct SatGrid {
    int rows, width, last_column;
    bool plan_contacts;
    struct Site { Point point; Rectangle box; };
    struct Net { std::string name; bool port; std::vector<std::vector<int>> groups; };
    struct Window {
        std::map<int,int> owners; // site -> zero-based frozen net
        std::map<int,int> pins,offsets;
        std::set<int> frozen;
        std::map<std::pair<int,int>,bool> cuts; // global track, column
    };
    std::optional<Window> window;
    std::map<int,Site> sites;
    std::vector<Net> nets;
    std::vector<GateContext> contact_rows;
    std::vector<std::pair<int,int>> edges;
    std::vector<std::pair<int,int>> cpo_pairs;
    // [site, site, different-owner conflict, same-owner conflict]
    std::vector<std::array<int,4>> conflicts;
};
enum class SatStatus { Sat, Unsat, Timeout, Unsupported, Error };
struct SatRoute {
    SatStatus status=SatStatus::Error;
    std::string detail;
    std::vector<NetRoute> tracks;
    std::vector<CutPlan> rows;
};
struct WindowBudget {
    std::chrono::steady_clock::time_point deadline;
    std::chrono::steady_clock::duration elapsed{};
    int remaining;
    std::vector<CutPlan> rows;
};
SatRoute solve_sat(const SatGrid&,std::chrono::steady_clock::time_point deadline,
                   const std::atomic<bool>* cancel = nullptr);
}
