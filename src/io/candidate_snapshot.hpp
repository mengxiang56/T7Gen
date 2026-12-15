#pragma once
#include "core.hpp"
#include "tech/tsmc7/multirow.hpp"

namespace stdgen {
// Immutable for the lifetime of one CLI invocation. Workers only publish
// complete, content-addressed records and never consult them during search.
class CandidateSnapshots {
    std::filesystem::path directory;
    std::string identity;
public:
    CandidateSnapshots(const Config&,const char* config_file,size_t index);
    void observe(const Cell&,const Config&,const Placement&,const char* stage,
                 unsigned trial,unsigned variant,unsigned seed,
                 const std::vector<NetRoute>&,const placement::RouteConflict*,
                 const std::vector<NetRoute>* prior=nullptr,
                 const std::string& parent={},int step=-1,int option=-1) const;
    void recheck(const Cell&,const Config&,const std::filesystem::path&) const;
};
}
