#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace stdgen {
class CandidateSnapshots;
struct Config {
    std::filesystem::path cdl, output;
    int rows = 0;
    static constexpr char technology[] = "tsmc7-h240-p57-svt";
    bool emit_route_alternatives = false;
    bool complex_channel = false;
    bool save_width_steps = false;
    int max_metal_layer = 2;
    static constexpr int max_generation_seconds = 3600;
    int seconds = max_generation_seconds;
    using Clock=std::chrono::steady_clock;
    Clock::time_point deadline=Clock::time_point::max();
    void start_budget() {
        deadline=seconds ? Clock::now()+std::chrono::seconds(seconds) : Clock::time_point::max();
    }
    bool library_neighbors = false;
    int fixed_width_nm = 0;
    bool static_m0_protection = true;
    bool negotiated_routing = true;
    bool sat_fallback = false;
    int gate_tap_rows = 0; // maximum active rows per signal PO landing group, zero keeps full sharing
    int sat_seconds = 180, sat_top_k = 3;
    std::string global_placer = "sa";
    std::string h240_lef_kit{}, fixed_devices{}, fixed_cpo{};
    std::string h240_powered_verilog{};
    std::string fusion_map{};
    const CandidateSnapshots* snapshots = nullptr;
};

struct Fet {
    std::string name, drain, gate, source, bulk;
    bool pmos;
    int fins;
    std::string model{}, length{};
    bool other_parameters = false;
};

struct Cell {
    std::string name;
    std::vector<std::string> pins;
    std::vector<Fet> devices;
    std::size_t filtered_devices = 0;
    // Optional soft groups, indexed into the original expanded device list.
    std::vector<std::vector<std::size_t>> instances{};
};

struct Placed {
    Fet fet;
    int x;             // left diffusion column; gate at x+1, right diffusion at x+2
    bool flipped;      // true when source is on the left
    int row = 0;       // physical row pair counted from the bottom
};

enum class H240MetalStyle { Compact, ExtendedPins, TrackAligned };
struct H240PinLanding {
    std::string net;
    int column=0,track=0,cy=0,mask=0,anchor_col=-1;
};

struct NetRoute;
struct Placement {
    std::vector<Placed> n, p;
    int width;         // rightmost diffusion column
    int reported_width = -1; // global placement reports the number of columns
    int inner_access_col = -1; // optional H240 diffusion contact on an interior M0 track
    int inner_access_track = 0;
    bool extra_routing_site = false;
    bool m2_jumps = false;
    int jump_track = 0;
    H240MetalStyle metal_style = H240MetalStyle::Compact;
    int isolated_m2_y = 0; // half nm; optional physical track for a single jumper
    H240PinLanding pin_landing{};
    bool flexible_contacts = false;
    bool plan_contacts = false;
    bool gate_strap_access = false;
    int signal_bridge_row = -1; // use topology-selected in-row MP/CMD in native row views
    int md_bridge = -1;
    int bridge_source_n = -1, bridge_source_p = -1; // MP straps from OD ends to an unused MD column
    bool packed_rows = false; // row origins and cell width selected by the H240 global placer
    bool extend_pode = false; // permit a unilateral gate to use the opposite PODE column
    std::vector<int> cmd_sites{};
    std::vector<std::array<int,4>> fixed_cpo{}; // optional fixed FEOL in half-nm
    std::pair<int,int> diffusion_vg_site{-1,-1};
    std::vector<std::pair<int,int>> diffusion_vg_sites{};
    std::vector<int> gate_vd_columns{}; // square MP contacts assigned VD instead of VG
    bool narrow_m2_tracks=false;
    std::array<int,2> gap_strap{{-1,-1}}; // optional in-row MP across two facing PODEs
    struct { int row=-1,cut=0,removed=0,parent_cpp=0; } compaction{}; // pre-routing half-CPP axes
    bool from_row_trails = false; // provenance for feedback telemetry
    // Optional donor trees from independently routed tiles. The destination
    // router must revalidate connectivity, geometry and access before reuse.
    std::shared_ptr<const std::vector<NetRoute>> route_seeds{};
};

// Routing coordinates encode the column and track. H240 drawing uses the
// column and track to recover precise half-nanometre geometry.
// z=0 is a device contact, then odd levels are metals and even levels are vias.
struct Point { int x, y, z; int col = -1; };
struct NetRoute {
    std::string name;
    std::vector<Point> terminals;
    std::vector<std::pair<Point,Point>> edges;
    Point pin;  // z=-1 for a routed internal net without an external port
    bool connected = true;
    std::vector<std::vector<Point>> paths{};  // individual A* branches, including drawn via levels
};
std::vector<Cell> read_cdl(const std::filesystem::path&);
namespace placement { struct RouteConflict; struct RepairCandidate; }
struct PlacementFeedback {
    std::chrono::steady_clock::time_point deadline;
    std::function<bool(const Placement&)> try_route;
    std::function<std::optional<Placement>()> finish_seed_batch{};
    std::function<std::optional<Placement>(const std::vector<Placement>&)> try_route_batch{};
    std::function<bool()> cancelled{};
    size_t batch_workers=1;
    // A verified solution may be refined down to this half-CPP floor.
    // The route callback owns the remaining deadline after publication.
    std::optional<int> refinement_floor{};
    // The incumbent has upper-layer wiring that an equal-width peer may avoid.
    std::function<bool()> compare_wiring{};
    std::vector<placement::RepairCandidate> repair_candidates(const Cell&,const Config&,const Placement&,
            const placement::RouteConflict&,const std::vector<NetRoute>&,std::chrono::steady_clock::time_point) const;
};
Placement place(const Cell&, const Config&, const PlacementFeedback* = nullptr, std::vector<Placement>* single_row_orders=nullptr);
struct H240Candidate {
    Placement placement;
    std::vector<NetRoute> routes;
    int jumps=0;
};
namespace n7 { struct RowGeometry; }
std::vector<NetRoute> route_h240(const Cell&, Placement&, const Config&, std::vector<H240Candidate>* = nullptr,
                                 bool probe_minimum = false, n7::RowGeometry* verified_geometry = nullptr);
void validate_n7(const Cell&);
void write_n7(const std::filesystem::path&, const Cell&, const Placement&, const std::vector<NetRoute>&);
}

