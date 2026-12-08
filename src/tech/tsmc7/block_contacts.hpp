#pragma once
#include "tech/tsmc7/multirow.hpp"
#include <map>
#include <stdexcept>
namespace stdgen::n7 {
class ContactCheckInconclusive : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
// Equivalent MD (even column) and MP (odd column) sites of one terminal.
struct DiffusionGroup {
    std::string net;
    std::vector<std::pair<int,int>> sites; // half-CPP column, row-local M0 track
};
std::vector<DiffusionGroup> block_diffusions(const Cell&,const Placement&);
std::vector<DiffusionGroup> block_contacts(const Cell&,const Placement&,bool include_cross_block_gates);
bool block_contacts_feasible(const std::vector<DiffusionGroup>&,
                             std::chrono::steady_clock::time_point deadline);
}
