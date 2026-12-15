#pragma once
#include "core.hpp"

namespace stdgen::placement {
// Work in half-pitch diffusion coordinates. Preserve row membership and
// device identity. Moves leave the verified parent and donor forest intact.
std::vector<Placement> compact_rows(const Placement& parent,int rows,int width,
                                    size_t limit,Config::Clock::time_point deadline);
// Exchange bounded paired intervals across rows at the target width.
std::vector<Placement> exchange_rows(const Placement&,int rows,int width,size_t limit,
                                     Config::Clock::time_point deadline);
// Jointly reopen and rethread several windows at a specified target.
std::vector<Placement> rethread_rows(const Cell&,const Placement&,int rows,int width,
                                     size_t limit,Config::Clock::time_point deadline);
// Feed a shortlist back to the ordinary routing queue. No private router,
// output policy or clock for compact candidates.
std::vector<Placement> refinement_batch(const Cell&,const Config&,const Placement&,
                                        int width,size_t limit,Config::Clock::time_point);
}
