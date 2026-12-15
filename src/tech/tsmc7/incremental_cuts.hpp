#pragma once
#include "tech/tsmc7/cuts.hpp"
#include <array>
#include <cstdint>
namespace stdgen::n7 {
inline std::vector<CutSite> cut_conflict(const CutRow& row,int width) {
    struct Memo {
        std::vector<int> key;
        std::vector<CutSite> witness;
    };
    // Check the complete row identity. A hash collision only replaces a cache entry.
    static thread_local std::array<Memo,1024> table;
    static thread_local std::vector<int> signature;
    signature.clear();
    signature.push_back(width);
    for (const auto& [track,axis]:row) {
        signature.push_back(track);
        signature.push_back(int(axis.size()));
        for (const auto& [col,site]:axis) {
            signature.insert(signature.end(),{col,site.track,site.col,site.owner,site.via,site.via_owner});
        }
    }
    std::uint64_t hash=0;
    for (auto v:signature) hash=(hash ^ std::uint32_t(v))*1099511628211ULL;
    auto& bucket=table[hash%table.size()];
    if (bucket.key!=signature) {
        std::vector<CutSite> witness;
        realize_cut_row(row,width,nullptr,&witness,true);
        bucket.key=signature;
        bucket.witness=std::move(witness);
    }
    return bucket.witness;
}
}
