#pragma once
#include "tech/tsmc7/cuts.hpp"

namespace stdgen::n7 {
inline std::vector<CutSite> cut_conflict(const CutRow& row,int width) {
    std::vector<CutSite> witness;
    realize_cut_row(row,width,nullptr,&witness,true);
    return witness;
}
}
