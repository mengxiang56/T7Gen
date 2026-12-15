#pragma once
#include <atomic>
#include "core.hpp"
#include <chrono>
#include <algorithm>
#include <optional>
#include <memory>
namespace stdgen::placement { struct RouteConflict; }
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
bool native_metal_edges_ok(const RowGeometry&,int width,int rows,std::string* failure=nullptr);
RowGeometry shape_pin_stems(const RowGeometry&,int width,int rows);
std::optional<RowGeometry> pack_column_stems(const RowGeometry&,int width,int rows);
bool pin_windows(const RowGeometry&,const Cell&,int width,int rows,std::string& failure);
std::optional<RowGeometry> legalize_row_access(const RowGeometry&,int width,int rows,std::chrono::steady_clock::time_point deadline,unsigned seed,std::string* failure=nullptr);
struct SatRoute;
struct WindowBudget;
struct RowRouteInputs;
// Connect replays child trees, joins their ports and tries one insertion pass.
// Assemble also allows repeated insertions and incumbent exchange.
// Replay only validates donor trees and reports the reusable count.
enum class RouteEffort { Explore, Screen, Deep, Local, Replay, Shorten, Refine, Assemble, Compete, Connect };
struct RouteBudget {
    size_t population;
    int generations;
    std::chrono::seconds wall;
};
constexpr RouteBudget route_budget(RouteEffort effort) {
    // Shortening is a bounded edit of an existing forest, with no new population.
    if (effort==RouteEffort::Refine) return {0,0,std::chrono::seconds(2)};
    if (effort==RouteEffort::Shorten) return {0,0,std::chrono::seconds(1)};
    if (effort==RouteEffort::Local) return {8,0,std::chrono::seconds(1)};
    if (effort==RouteEffort::Explore) return {8,3,std::chrono::seconds(3)};
    return effort==RouteEffort::Deep ? RouteBudget{48,64,std::chrono::seconds(45)}
                                    : RouteBudget{16,12,std::chrono::seconds(5)};
}
std::optional<int> gate_landing_failure(const RowRouteInputs&,std::string& evidence);
std::optional<int> compulsory_cut_failure(const RowRouteInputs&,std::string& evidence);
long long routing_pressure(const RowRouteInputs&);
size_t relocate_trees(const RowRouteInputs&,std::vector<NetRoute>&);
int contact_demand(const RowRouteInputs&);
std::pair<int,int> repair_demand(const RowRouteInputs&,const std::vector<NetRoute>&);
std::shared_ptr<const RowRouteInputs> prepare_row_route(const Cell&,const Placement&,const Config&,bool& cpo_rejected);
bool gate_taps_connected(const Cell&,const Placement&,const Config&,const std::vector<NetRoute>&);
std::vector<NetRoute> route_whole(const Cell&,const Placement&,const Config&,unsigned seed,std::chrono::steady_clock::time_point deadline,SatRoute* fallback=nullptr,bool* exhausted=nullptr,bool* cpo_rejected=nullptr,std::shared_ptr<const RowRouteInputs> prepared={},WindowBudget* window=nullptr,RouteEffort effort=RouteEffort::Screen,const std::atomic<bool>* cancel = nullptr,placement::RouteConflict* conflict=nullptr,const std::vector<NetRoute>* prior=nullptr);
void generate_native_rows(const Cell&,const Config&);
void write_rows(const std::filesystem::path&,const Cell&,const RowGeometry&);

}
