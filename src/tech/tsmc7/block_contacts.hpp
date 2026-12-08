#pragma once
#include "tech/tsmc7/multirow.hpp"
#include <map>
#include <stdexcept>
namespace stdgen::n7 {
class ContactCheckInconclusive : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
// One physical diffusion terminal may have several equivalent MD sites.
// Gates are deliberately unconstrained until the other rows' PO is known.
struct DiffusionGroup {
    std::string net;
    std::vector<std::pair<int,int>> sites; // half-CPP column, row-local M0 track
};
std::vector<DiffusionGroup> block_diffusions(const Cell&,const Placement&,const Config&);
bool block_contacts_feasible(const std::vector<DiffusionGroup>&,
                             std::chrono::steady_clock::time_point deadline);
}
