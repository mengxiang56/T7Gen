#pragma once
#include "core.hpp"
#include <map>
namespace stdgen::placement {
std::vector<int> diffusion_components(const Cell&);
std::vector<Cell> fusion_tiles(const Cell&,int bands,unsigned seed,const PlacementFeedback& budget);
std::vector<Cell> cone_tiles(const Cell&,int bands,unsigned seed,const PlacementFeedback& budget);
std::optional<Placement> clone_tile(const Cell& origin,const Placement&,const Cell& target);
}
