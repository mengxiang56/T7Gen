#pragma once
#include "../core.hpp"
#include <chrono>
#include <optional>
namespace stdgen::n7 {
struct Rectangle { int layer,mask,left,bottom,right,top; };
struct Label { int layer,type,x,y; std::string name; int tile=-1; bool access=false; };
struct RowGeometry {
    std::string owner;
    std::vector<Rectangle> boxes;
    std::vector<Label> labels;
    std::vector<std::size_t> boundary_straps;
    void box(int layer,int mask,int x1,int y1,int x2,int y2);
    void text(int layer,const std::string& name,int x,int y,int type);
};
inline void routing_owner(RowGeometry& g,const std::string& n) {g.owner=n;}
RowGeometry shape_pin_stems(const RowGeometry&,int width,int rows);
bool pin_windows(const RowGeometry&,const Cell&,int width,int rows,std::string& failure);
std::optional<RowGeometry> legalize_row_access(const RowGeometry&,int width,int rows,std::chrono::steady_clock::time_point deadline,unsigned seed);
std::vector<NetRoute> route_whole(const Cell&,const Placement&,const Config&,unsigned seed,std::chrono::steady_clock::time_point deadline);
void generate_native_rows(const Cell&,const Config&);
void write_rows(const std::filesystem::path&,const Cell&,const RowGeometry&);

}
