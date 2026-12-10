#include "placement/row_assignment.hpp"
#include "placement/placement_internal.hpp"

#include <algorithm>
#include <map>
#include <numeric>
#include <tuple>

namespace stdgen::placement {
namespace {
struct Partial {
    std::vector<int> assignment, widths;
    std::vector<std::pair<int,int>> spans;
    int occupied=0, peak=0, vertical=0, crossing=0;
    // Per-net terminal counts on each row and on its busiest row.
    std::vector<int> loads, anchors;
    long long squared_width=0;

    auto rank() const { return std::tie(peak,crossing,vertical,squared_width,assignment); }
};
}

// Expand the widest local shapes first. A row's load is its block extent in
// half-CPP columns. Each non-supply G/D/S net pays once per crossed row seam.
std::vector<std::vector<int>> ranked_row_assignments(const std::vector<Placement>& blocks,
                                                      int nrows,const PlacementFeedback* feedback) {
    if (nrows<1 || size_t(nrows)>blocks.size()) return {};
    std::vector<size_t> order(blocks.size());
    std::iota(order.begin(),order.end(),0);
    std::stable_sort(order.begin(),order.end(),[&](size_t a,size_t b){return blocks[a].width>blocks[b].width;});

    std::map<std::string,int> ids;
    std::vector<std::map<int,int>> nets(blocks.size());
    for (size_t b:order) {
        auto& local=nets[b];
        for (const auto* band:{&blocks[b].n,&blocks[b].p}) for (const auto& d:*band)
            for (const auto* name:{&d.fet.gate,&d.fet.source,&d.fet.drain})
                if (!is_supply(*name) && *name!="VPP" && *name!="VBB")
                    ++local[ids.emplace(*name,ids.size()).first->second];
    }

    Partial empty;
    empty.assignment.resize(blocks.size(),-1);
    empty.widths.resize(nrows);
    empty.loads.resize(nrows*ids.size());
    empty.anchors.resize(ids.size());
    empty.spans.resize(ids.size(),{nrows,-1});
    std::vector<Partial> beam{std::move(empty)};
    constexpr size_t capacity=128;
    for (size_t i=0;i<order.size();++i) {
        if (feedback && ((feedback->cancelled && feedback->cancelled()) ||
                         std::chrono::steady_clock::now()>=feedback->deadline)) return {};
        size_t b=order[i];
        std::vector<Partial> next;
        for (const auto& partial:beam) for (int r=0;r<nrows;++r) {
            bool vacant=partial.widths[r]==0;
            int occupied=partial.occupied+vacant;
            if (size_t(nrows-occupied)>order.size()-i-1) continue;
            auto& child=next.emplace_back(partial);
            child.assignment[b]=r;
            child.occupied=occupied;
            const int w=blocks[b].width;
            child.squared_width+=1LL*w*(2LL*child.widths[r]+w);
            child.widths[r]+=w;
            child.peak=std::max(child.peak,child.widths[r]);
            for (auto [id,count]:nets[b]) {
                int& load=child.loads[r*ids.size()+id];
                load+=count;
                child.crossing+=count-std::max(0,load-child.anchors[id]);
                child.anchors[id]=std::max(child.anchors[id],load);
                auto& [lo,hi]=child.spans[id];
                if (hi>=0) child.vertical+=std::max(0,lo-r)+std::max(0,r-hi);
                lo=std::min(lo,r);
                hi=std::max(hi,r);
            }
        }
        size_t keep=std::min(capacity,next.size());
        std::partial_sort(next.begin(),next.begin()+keep,next.end(),
                          [](const Partial& a,const Partial& b){return a.rank()<b.rank();});
        next.resize(keep);
        beam=std::move(next);
    }
    std::vector<std::vector<int>> result;
    std::map<int,std::vector<std::vector<int>>> by_width;
    for (auto& candidate:beam) by_width[candidate.peak].push_back(std::move(candidate.assignment));
    for (size_t rank=0;result.size()<beam.size();++rank)
        for (auto& entry:by_width) if (rank<entry.second.size())
            result.push_back(std::move(entry.second[rank]));
    return result;
}
}
