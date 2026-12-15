#pragma once
#include "placement/partition_tiles.hpp"
#include "tech/tsmc7/multirow.hpp"
#include <map>
#include <tuple>

namespace stdgen::placement::tiles {
using Span=std::pair<int,int>;
using Contour=std::map<std::string,Span>;
struct Profile {
    Placement p;
    Contour spans;
    int cost=0;
    size_t missing=0;
    bool operator<(const Profile& other) const {
        return std::tie(missing,cost)<std::tie(other.missing,other.cost);
    }
};


bool stopped(const PlacementFeedback&);
bool shared_seam(const Placement&,int offset);
bool contour_seam(const Placement&,const Placement&,int rows,bool flip);
bool align_pair(const Cell&,std::vector<Cell>& columns,std::vector<size_t>& permutation,
                const PlacementFeedback&);
bool printable_row(const Placement&);
bool printable(const Placement&);
Profile profile(Placement);
Placement translated(const Placement&,int width,int shift,bool mirror);
void append_donors(std::vector<NetRoute>&,const std::vector<NetRoute>&,int width,int shift,bool mirror,int row,bool flip);
int interaction(const Profile&,const Profile&,int distance);
using Frontier=std::vector<std::vector<Profile>>;
void grow_columns(const Cell&,const Config&,const std::vector<Cell>&,const Frontier&,const PlacementFeedback&,
                  const Publish&,unsigned seed);
void grow_stack(const Cell&,const Config&,const std::vector<Cell>&,const Frontier&,const PlacementFeedback&,
                const Publish&,int width,unsigned seed);
}
