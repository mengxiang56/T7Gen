#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace stdgen {
struct Config {
    std::filesystem::path cdl, output;
    int rows, gs_relax, vt, lg, lext, cpp, tfin, nppn;
    std::string technology = "asap7";
    bool emit_route_alternatives = false;
    bool complex_channel = false;
    bool save_width_steps = false;
    int max_metal_layer = 2;
    static constexpr int max_generation_seconds = 3600;
    int seconds = max_generation_seconds;
    bool library_neighbors = false;
    int fixed_width_nm = 0;
    bool static_m0_protection = true;
    bool negotiated_routing = true;
    bool sat_fallback = false;
    int sat_seconds = 180, sat_top_k = 3;
    std::string global_placer = "sa";
    std::string h240_lef_kit{}, fixed_devices{}, fixed_cpo{};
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
    std::size_t source_index = 0;
    // Net names in CDL discovery order with estimated original Net_P address offsets.
    std::vector<std::pair<std::string, std::size_t>> parsed_nets = {};
    std::size_t filtered_devices = 0;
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
    int column=0,track=0,cy=0,mask=0;
};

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
};

// Physical coordinates use integer nm, matching the recovered writer's drawing units.
// z=0 is a device contact, 1 the horizontal metal, 2 the via,
// 3 the vertical metal, 4 the via to the pin metal, 5 the external pin metal.
struct Point { int x, y, z; int col = -1; }; // logical half-CPP column, also for degenerate physical pitches
struct NetRoute {
    std::string name;
    std::vector<Point> terminals;
    std::vector<std::pair<Point,Point>> edges;
    Point pin;  // z=-1 for a routed internal net without an external port
    bool connected = true;
    std::vector<std::vector<Point>> paths{};  // individual A* branches, including drawn via levels
};
std::vector<Cell> read_cdl(const std::filesystem::path&,bool local_shorts=false);
struct PlacementFeedback {
    std::chrono::steady_clock::time_point deadline;
    std::function<bool(const Placement&)> try_route;
    std::function<std::optional<Placement>()> finish_seed_batch{};
};
Placement place(const Cell&, const Config&, const PlacementFeedback* = nullptr);
std::vector<NetRoute> route(const Cell&, const Placement&, const Config&);
struct H240Candidate {
    Placement placement;
    std::vector<NetRoute> routes;
    int jumps=0;
};
std::vector<NetRoute> route_h240(const Cell&, Placement&, const Config&, std::vector<H240Candidate>* = nullptr, bool probe_minimum = false);
void validate_n7(const Cell&);
void write_n7(const std::filesystem::path&, const Cell&, const Placement&, const std::vector<NetRoute>&);
void write_gds(const std::filesystem::path&, const Cell&, const Placement&,
               const Config&, const std::vector<NetRoute>&, bool debug);
}

