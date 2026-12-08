#pragma once
#include "core.hpp"
#include <chrono>
#include <algorithm>
#include <optional>
#include <memory>
namespace stdgen::n7 {
struct Rectangle { int layer,mask,left,bottom,right,top; };
struct Label { int layer,type,x,y; std::string name; int tile=-1; bool access=false; };
struct RowGeometry {
    std::string owner;
    std::vector<Rectangle> boxes;
    std::vector<Label> labels;
    std::vector<std::size_t> boundary_straps;
    void box(int l,int m,int a,int b,int c,int d) {
        boxes.push_back({l,m,std::min(a,c),std::min(b,d),std::max(a,c),std::max(b,d)});
    }
    void text(int l,const std::string& n,int x,int y,int t) {labels.push_back({l,t,x,y,n});}
};
inline void routing_owner(RowGeometry& g,const std::string& n) {g.owner=n;}
bool native_metal_edges_ok(const RowGeometry&,int width,int rows);
RowGeometry shape_pin_stems(const RowGeometry&,int width,int rows);
bool pin_windows(const RowGeometry&,const Cell&,int width,int rows,std::string& failure);
std::optional<RowGeometry> legalize_row_access(const RowGeometry&,int width,int rows,std::chrono::steady_clock::time_point deadline,unsigned seed);
struct SatRoute;
struct WindowBudget;
struct RowRouteInputs;
std::shared_ptr<const RowRouteInputs> prepare_row_route(const Cell&,const Placement&,const Config&,bool& cpo_rejected);
std::vector<NetRoute> route_whole(const Cell&,const Placement&,const Config&,unsigned seed,std::chrono::steady_clock::time_point deadline,SatRoute* fallback=nullptr,bool* exhausted=nullptr,bool* cpo_rejected=nullptr,std::shared_ptr<const RowRouteInputs> prepared={},WindowBudget* window=nullptr);
void generate_native_rows(const Cell&,const Config&);
void write_rows(const std::filesystem::path&,const Cell&,const RowGeometry&);

}
