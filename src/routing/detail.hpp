#pragma once

#include "core.hpp"
#include "tech/tsmc7/incremental_cuts.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace stdgen::n7 { struct SatGrid; }

namespace stdgen::routing_detail {

// The search graph uses horizontal and vertical metal levels.
// Intermediate cut levels 2 and 4 are expanded when storing the result.
struct Node {
    int col, track, z;
    bool operator<(const Node& rhs) const {
        return std::tie(col, track, z) < std::tie(rhs.col, rhs.track, rhs.z);
    }
    bool operator==(const Node& rhs) const {
        return col == rhs.col && track == rhs.track && z == rhs.z;
    }
};

using Access = std::vector<Node>;  // equivalent contacts for one physical terminal
struct Job {
    std::string name;
    std::vector<Access> contacts;
    bool external;
    std::vector<std::pair<std::size_t,std::size_t>> spanning_tree;
    Node virtual_site{0,0,7};
    bool metal_gate_tree=false; // gate alternatives are landings, not implicit PO wires
};

// Coarse M0 row and M1 boundary demand for prepared spanning trees.
long long channel_pressure(const std::vector<Job>& jobs);

using Row = std::map<int,std::string>;

struct RouteDiagnostics {
    struct Failure {
        int left=std::numeric_limits<int>::max(),right=-1,first_row=std::numeric_limits<int>::max(),last_row=-1;
        std::set<size_t> blockers;
        std::set<int> cut_rows;
        void include(Node n) {
            left=std::min(left,n.col); right=std::max(right,n.col);
            first_row=std::min(first_row,n.track/12); last_row=std::max(last_row,n.track/12);
        }
    };
    std::map<std::string,Failure> nets;
    std::set<int> invalid_cut_rows;
};

// One observation per failed branch attempt. Keep counts per tree edge and reason.
struct BranchFailures {
    struct Sample {
        unsigned count=0;
        std::optional<std::pair<Node,Node>> cuts;
    };
    std::map<std::tuple<std::string,size_t,size_t,std::string>,Sample> edges;
    void add(const std::string& net,size_t i,size_t j,const char* reason,
             const std::optional<std::pair<Node,Node>>& cuts) {
        auto& sample=edges[{net,i,j,reason}];
        if (!sample.count) sample.cuts=cuts;
        ++sample.count;
    }
};
struct NegotiationCosts {
    std::vector<int> demand,history;
    int present=0;
    explicit NegotiationCosts(size_t size):demand(size),history(size,1) {}
    std::int64_t price(size_t i,int base) const {
        return std::int64_t(base)*history[i]*(1+std::int64_t(present)*demand[i]);
    }
};
// Row-local committed z=0 landings. Copies share the placement geometry and
// memoized colorability decisions, but have independent sets of selected sites.
class ContactRows {
    struct Rules;
    std::shared_ptr<Rules> rules;
    using Sites=std::vector<std::vector<int>>; // column -> sorted local tracks
    std::vector<std::shared_ptr<Sites>> sites;
    void record(Node);
public:
    void initialize(const Placement&,int rows,std::chrono::steady_clock::time_point deadline);
    void detach_cache(); // private color memo and preferred assignment for one GA slot
    bool allows(Node landing) const;
    bool add(Node landing);  // leave the row unchanged on failure
    void record(const NetRoute&); // replay an already checked tree
};
class Tracks {
public:
    using Bits=std::vector<std::uint64_t>;
    Tracks(int columns,int rows,int cap=2);
    int last,top;
    int physical_rows,levels;
    std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max();
    const std::atomic<bool>* cancel = nullptr;
    bool expired() const {
        return (cancel && cancel->load(std::memory_order_relaxed)) ||
               (deadline!=std::chrono::steady_clock::time_point::max() && std::chrono::steady_clock::now() >= deadline);
    }
    // Grid geometry is immutable during a population search. Cache each
    // node independently so workers reading unrelated halos never serialize.
    struct Halo {
        std::once_flag ready;
        std::vector<size_t> sites;
    };
    using HaloCache=std::vector<Halo>;
    std::shared_ptr<HaloCache> halos,same_net_halos,window_halos;
    using PinWindows=std::vector<const std::vector<size_t>*>;
    std::vector<PinWindows> pins;
    const std::vector<size_t>& window_blockers(int col,int track) const;
    PinWindows pin_windows(int col,int bottom,int stem_top,const Bits& used) const;
    const PinWindows* lost_pin(const Bits& used) const;
    void protect_pins(const Bits& used);
    bool accept_pin_access(const NetRoute&,const Bits& added);
    const std::vector<int>* landing_cost=nullptr;
    const std::vector<int>* cut_prices=nullptr;
    const std::vector<int>* owner_prices=nullptr;
    const NegotiationCosts* negotiation=nullptr;
    bool static_m0_protection=true;
    bool variable_via0=false;
    bool capture_donors=false;
    bool prefer_lower=false;
    int via_cost=0,upper_cost=0;
    BranchFailures* failures=nullptr;
    RouteDiagnostics* diagnostics=nullptr;
    bool m2_jumps = false;
    int jump_track=0;
    bool plan_contacts=false;
    const Placement* devices_layout=nullptr;
    ContactRows contacts;
    std::shared_ptr<const std::set<std::pair<int,int>>> cpo_pairs;
    int bridge=-1;
    Bits occupied,blocked,devices;
    std::size_t node_count() const;
    std::size_t index(Node n) const;
    static void mark(Bits& bits,std::size_t i);
    static bool has(const Bits& bits,std::size_t i);
    void reserve(const Bits& used,const Bits& keepout);
    bool geometry_conflict(Node a,Node b,n7::NetRelation relation) const;
    const std::vector<size_t>& halo(Node n,n7::NetRelation relation) const;
    void mark_keepout(Bits& bits,Node n,n7::NetRelation relation=n7::NetRelation::Different) const;
    Point physical(Node n) const;
    struct Neighbors {
        std::array<Node,6> nodes;
        std::size_t count=0;
        void push_back(Node n) {nodes[count++]=n;}
        const Node* begin() const {return nodes.data();}
        const Node* end() const {return nodes.data()+count;}
    };
    Neighbors neighbors(Node a) const;
};

using CutRows=std::vector<n7::CutRow>;
using CutWitness=std::vector<std::pair<int,Node>>;

// One price field per fixed-placement population, shared across retried trees.
struct CutHistory {
    std::vector<int> prices;
    std::vector<unsigned> hits;
    std::map<size_t,std::vector<int>> owner_cost;
    const std::vector<int>* for_owner(size_t net) const;
    void contest(const Tracks& grid,size_t owner,Node n);
    std::vector<size_t>* journal=nullptr;
    void hit(size_t index);
    unsigned updates=0;
    explicit CutHistory(size_t count):prices(count),hits(count) {}
    void learn(const Tracks& grid,const CutWitness& conflict);
};

struct PairWindows {
    struct Window {Node center;unsigned visits;};
    std::map<std::pair<size_t,size_t>,std::vector<Window>> pairs;
    enum class Action {Single,Joint,Hold};
    Action observe(size_t a,size_t b,Node n);
};

struct BranchCutCheck {
    const CutRows& occupied;
    int owner,width;
    unsigned& intercepts;
    CutWitness blockers;
    size_t failed_link=0;
    CutHistory* history=nullptr;
};

using PairSolution=std::array<NetRoute,2>;

// A resource is overused when an actual vertex lies in another net's
// printed spacing halo. Two unoccupied, overlapping halos are harmless.
struct NegotiatedRoute {
    std::optional<NetRoute> route;
    std::vector<Node> used;
    std::vector<size_t> keepout;

    NegotiatedRoute()=default;
    NegotiatedRoute(NetRoute path,const Tracks& grid);
    void account(NegotiationCosts& costs,int change) const;
};

struct Congestion {
    std::set<Node> sites;
    std::vector<std::set<size_t>> neighbors;
    std::vector<size_t> active;
    size_t missing=0, pairs=0;
    Congestion(const Tracks& grid,const NegotiationCosts& costs,const std::vector<NegotiatedRoute>& routes);
    std::vector<size_t> compatible(const std::vector<NegotiatedRoute>& routes) const;
};

Row row_columns(const std::vector<Placed>& devices);
void make_spanning_tree(Job& job);
bool translate_tree(NetRoute&,const Job&,int last_column);
bool covers_contacts(const NetRoute&,const Job&);
bool connected_on_placement(const NetRoute&,const Job&);
std::vector<Job> build_jobs(const Cell& cell, const Placement& p, bool build_tree=true);
struct NetOrder {
    bool scarcity=true;
    std::optional<size_t> first{};
    void apply(std::vector<size_t>& shuffled,const Tracks&,const std::vector<Job>&,
               const std::vector<size_t>& genes) const;
};
NetOrder recovery_order(size_t slot,unsigned wave,const std::vector<size_t>& missing);
void price_access_group(const Tracks&,const Access&,std::vector<int>& costs);
void add_corridor_prices(const Tracks::Bits& keepout,std::vector<int>& prices);
int level(Node n);
int distance(Node a,Node b);
std::map<Node,size_t> compulsory_anchors(const std::vector<Job>&);
std::optional<int> gate_landing_failure(const std::vector<Job>&,int rows,std::string& evidence);
std::optional<int> compulsory_cut_conflict(const std::vector<Job>&,int rows,int width,std::vector<n7::CutSite>&);
void record_cut_node(CutRows& rows,Node n,int owner);
void record_cut_route(CutRows& rows,const NetRoute& net,int owner);
CutWitness row_witness(const n7::CutRow& row,int r,int width);
std::optional<std::pair<int,Node>> cut_victim(const CutWitness& witness,size_t failed,
        const std::vector<size_t>& genes,const std::set<size_t>& repaired,const std::vector<Job>& jobs);
std::optional<NetRoute> join_subtrees(const Tracks&,const Job&,const std::vector<const NetRoute*>&);
std::optional<NetRoute> route_job(const Tracks& tracks,const Job& job,
                                  const std::vector<std::size_t>& link_order,BranchCutCheck* check=nullptr);
std::optional<PairSolution> joint_cut_routes(const Tracks& background,const CutRows& fixed,
        const std::array<const Job*,2>& jobs,const std::array<size_t,2>& ids,
        const std::array<const Tracks::Bits*,2>& keepouts,Node hotspot,
        CutHistory& history,unsigned& intercepts,unsigned& trials,std::mt19937_64& seeds);
void verify_negotiated_routes(const Tracks& grid,const std::vector<NetRoute>& result);
enum class NegotiationMode { Standalone, Donor };
std::vector<NetRoute> pathfinder(Tracks grid,const std::vector<Job>& jobs,unsigned seed,
                                 NegotiationMode mode=NegotiationMode::Standalone);

std::vector<NetRoute> run_population(Tracks grid, std::vector<Job> jobs, unsigned long seed,
                                     bool probe, bool* exhausted=nullptr, n7::RouteEffort effort=n7::RouteEffort::Screen,
                                     placement::RouteConflict* conflict=nullptr,const std::vector<NetRoute>* prior=nullptr);
std::vector<NetRoute> search_routes(const Cell& cell, const Placement& placement, bool probe,
                                     unsigned variant=0, const std::vector<Job>* assigned=nullptr,
                                     Config::Clock::time_point deadline=Config::Clock::time_point::max());

n7::SatGrid sat_grid(Tracks& grid, const std::vector<Job>& jobs, const Placement& p);
n7::SatRoute repair_window(Tracks grid,const std::vector<Job>& jobs,const Placement& p,
        const std::vector<NetRoute>& population,const RouteDiagnostics& diagnostics,
        std::chrono::steady_clock::time_point deadline);
const std::vector<Job>& row_jobs(const n7::RowRouteInputs& prepared);
const n7::RowGeometry& row_devices(const n7::RowRouteInputs& prepared);
Tracks row_grid(const Placement&,const Config&,const n7::RowRouteInputs&);

} // namespace stdgen::routing_detail
