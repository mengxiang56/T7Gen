// Inspect the same internal grid and occupation bits used by Population.
#include "../routing.cpp"
#include "../model_pool.hpp"
#include <iostream>

namespace {
using namespace stdgen;
using namespace stdgen::n7;
void require(bool condition,const char* error) {if (!condition) throw std::runtime_error(error);}
void check_grid() {
    for (int rows:{2,3,4}) for (int cap:{2,3,4,5}) {
        Tracks grid(20,28,rows,true,cap);
        for (int r=0;r<rows;++r) for (int t:{2,4,6,8}) {
            int g=global_track(r,t);
            require(local_track(g)==t && signal_track(g),"mirrored device landing");
            require(y(g)==r*height+(r%2 ? height-y(t):y(t)),"H240 physical row coordinate");
        }
        std::set<Node> reached{{2,2,3}};
        std::vector<Node> work(reached.begin(),reached.end());
        for (std::size_t i=0;i<work.size();++i) for (auto b:grid.neighbors(work[i])) {
            require(b.z<grid.levels && b.track>=0 && b.track<=grid.top,"edge outside physical grid");
            if (reached.insert(b).second) work.push_back(b);
        }
        require(reached.count({2,global_track(rows-1,2),2*cap+1}),"top row and highest allowed layer reachable");
        Node via{6,4,4};
        Tracks::Bits occupied(grid.blocked.size()),blocked(occupied);
        Tracks::mark(occupied,grid.index(via)); grid.mark_keepout(blocked,via);
        auto reserved=grid;
        reserved.reserve(occupied,blocked);
        require(Tracks::has(reserved.blocked,grid.index({6,6,4})),"same-mask VIA1 keepout");
        auto can_climb=[](Tracks& g) {
            for (auto node:g.neighbors({6,6,3})) if (node.z==5) return true;
            return false;
        };
        require(!can_climb(reserved) && can_climb(grid),"blocked via unavailable until route is ripped");
    }
    for (int c:{0,2,4,6,12}) for (int t:{2,4,6,10,20}) {
        auto rect=[&](int z){return footprint(c,t,z,2052,1920);};
        auto m1=rect(3);
        require(m1.top-m1.bottom==240 && legal_m1_length(240) && !legal_m1_length(200) && !legal_m1_length(224) &&
                !legal_m1_length(320),"H240 M1 legal non-minimum-pitch dimension");
        auto m2=rect(5),m3=rect(7),m4=rect(9),m5=rect(11);
        require(m2.left>=m2_side_clearance && 2052-m2.right>=m2_side_clearance,"mirrored M2 side clearance");
        require(m2.mask==((t/2)%2 ? 255:256),"M2 mask track phase");
        require((m3.left+m3.right)%176==0 && m3.right-m3.left==48,"44 nm M3 axes and 24 nm width");
        require((m4.bottom+m4.top)%304==0 && m4.top-m4.bottom==76,"76 nm M4 axes and 38 nm width");
        require((m5.left+m5.right)%304==0 && m5.right-m5.left==76,"76 nm M5 axes and 38 nm width");
        for (int z:{4,6,8,10}) {
            auto cut=rect(z);
            for (int metal:{z-1,z+1}) {
                auto pad=rect(metal);
                if (metal==5 && cut.left<m2_side_clearance+60) continue; // edge cut is unavailable
                require(pad.left<=cut.left && pad.right>=cut.right &&
                        pad.bottom<=cut.bottom && pad.top>=cut.top,"via enclosure on both physical axes");
            }
        }
    }
    Rectangle stem{31,255,0,0,74,240},facing{31,255,0,479,74,719};
    require(track_conflict(stem,facing),"119.5 nm same-column M1 tips");
    ++facing.bottom;++facing.top;
    require(!track_conflict(stem,facing),"120 nm same-column M1 tips");
    Rectangle adjacent{31,256,114,359,188,599};
    require(track_conflict(stem,adjacent),"59.5 nm adjacent-column short M1 tips");
    ++adjacent.bottom;++adjacent.top;
    require(!track_conflict(stem,adjacent),"60 nm adjacent-column short M1 tips");
    adjacent.bottom=240;adjacent.top=480;
    require(!track_conflict(stem,adjacent),"flush M1 on distinct columns");
    Rectangle a{32,255,0,0,400,40},b{32,255,0,560,400,600};
    require(track_conflict(a,b),"M2 forbidden parallel spacing");
    b.mask=256;
    require(!track_conflict(a,b),"independent mask phase");
}
void check_cut_spacing() {
    const Rectangle a{159,250,0,0,40,40},v{159,250,0,80,40,120};
    const Rectangle m1{31,255,-17,-40,57,180}, wide{31,255,-21,-40,61,180};
    const Rectangle offset{31,255,-5,-40,69,180}, short_projection{31,255,-17,17,57,180};
    using R=NetRelation;
    require(!track_conflict(a,v,R::Same,&m1,&m1),"aligned same-net VIA0 at 20 nm");
    for (const auto* bad:{&wide,&offset,&short_projection})
        require(track_conflict(a,v,R::Same,bad,&m1),"invalid VIA0 narrow M1 exception");
    require(track_conflict(a,v,R::Different,&m1,&m1),"foreign vertical VIA0");
    for (int layer:{159,51}) {
        Rectangle l{layer,255,0,0,40,40},r{layer,256,114,0,154,40};
        require(!track_conflict(l,r,R::Same) && track_conflict(l,r,R::Different),"37 nm owner split");
        int own=layer==159 ? 64:74;
        r.left=40+own;r.right=r.left+40;
        require(!track_conflict(l,r,R::Same),"inclusive same-net horizontal threshold");
        --r.left;--r.right;
        require(track_conflict(l,r,R::Same),"under same-net threshold");
        r={layer,256,124,0,164,40};
        require(!track_conflict(l,r,R::Different),"foreign 42 nm horizontal threshold");
        --r.left;--r.right;require(track_conflict(l,r,R::Different),"foreign below 42 nm");
        r={layer,256,0,128,40,168};
        require(!track_conflict(l,r,R::Different),"foreign 44 nm vertical threshold");
        --r.bottom;--r.top;require(track_conflict(l,r,R::Different),"foreign below 44 nm");
    }
    Rectangle l{51,255,0,0,40,40},r{51,255,227,0,267,40};
    require(track_conflict(l,r,R::Same),"93.5 nm same color VIA1");
    ++r.left;++r.right;require(!track_conflict(l,r,R::Same),"94 nm same color VIA1");
    Tracks grid(32,28,2,true,2);
    const Node source{4,2,2}, neighbor{4,4,2};
    for (auto relation:{R::Same,R::Different,R::Same}) {
        Tracks::Bits bits(grid.blocked.size());
        grid.mark_keepout(bits,source,relation);
        require(Tracks::has(bits,grid.index(neighbor))==(relation==R::Different),
                "same-net and foreign via halo caches must stay separate");
    }
}
// A real branch and its cuts must cross each wall on the configured last layer.
void check_upper_branches() {
    for (int cap:{2,3,4,5}) {
        bool horizontal=cap%2==0;
        int cut_level=2*cap+1;
        auto attempt=[&](int permitted) {
            Tracks tracks(30,28,4,true,permitted);
            for (int t=0;t<=tracks.top;++t) for (int c=0;c<=tracks.last;++c) {
                if ((horizontal ? c : t)!=15) continue;
                for (int z=0;z<std::min(cut_level,tracks.levels);++z)
                    Tracks::mark(tracks.blocked,tracks.index({c,t,z}));
            }
            Node a{4,4,0},b{horizontal ? 26:4,horizontal ? 4:38,0};
            for (Node n:{a,b}) Tracks::mark(tracks.devices,tracks.index(n));
            Job job{"net",{{a},{b}},false,{}};
            make_spanning_tree(job);
            return route_job(tracks,job,{0});
        };
        auto route=attempt(cap);
        if (!route) throw std::runtime_error("forced connection failed on M"+std::to_string(cap));
        int top=0;
        for (auto [a,b]:route->edges) top=std::max({top,a.z,b.z});
        require(top==cut_level,"forced route does not reach target layer");
        if (cap>2) require(!attempt(cap-1),"lower layer crossed a blocked wall");
    }
}
void check_feedback() {
    z3::context c; z3::optimize o(c);
    auto x=c.int_const("x"),flip=c.bool_const("flip");
    o.add(x>=0 && x<=2);o.minimize(x);
    z3::expr_vector decisions(c); decisions.push_back(x);decisions.push_back(flip);
    std::set<std::pair<int,bool>> seen;
    PlacementFeedback f{std::chrono::steady_clock::now()+std::chrono::seconds(2),[&](const Placement& p){
        require(seen.emplace(p.width,p.extra_routing_site).second,"duplicate blocked placement");
        return p.width==1;
    }};
    auto p=placement::solve_pool(o,decisions,&f,[&](const z3::model& m){
        Placement layout{{},{},m.eval(x).get_numeral_int()};
        layout.extra_routing_site=m.eval(flip,true).is_true();
        return layout;
    });
    require(p.width==1 && seen.size()==3,"same-width retry before wider tier");
}

void check_negotiation() {
    Tracks grid(20,28,2,true,2);
    // build_jobs supplies M0 sites; route_job lands on their device contacts.
    Job fixed{"fixed",{{{2,2,1}},{{6,2,1}}},false,{}};
    Job movable{"movable",{{{2,2,1},{2,8,1}},{{6,2,1},{6,8,1}}},false,{}};
    make_spanning_tree(fixed);
    make_spanning_tree(movable);
    Job distant{"distant",{{{14,18,1}},{{18,18,1}}},false,{}};
    make_spanning_tree(distant);
    const auto solved=pathfinder(grid,{fixed,movable,distant},1);
    require(solved[0].connected && solved[1].connected && solved[2].connected,"negotiated alternate M0 landings");
    auto rival=fixed;
    rival.name="rival";
    const auto denied=pathfinder(grid,{fixed,rival},1);
    require(denied[0].connected!=denied[1].connected,"mandatory shared contact must prevent acceptance");
    auto blocked=grid;
    Tracks::mark(blocked.blocked,grid.index({2,2,1}));
    require(!pathfinder(blocked,{fixed},1).front().connected,"fixed physical obstacles must never become negotiable");

    auto cut=[&](int t,const char* name) {
        auto p=grid.physical({4,t,2});
        return NetRoute{name,{},{{p,p}},{0,0,-1},true};
    };
    // Two distinct, adjacent VIA0 sites. The spacing halo alone conflicts.
    std::vector<NegotiatedRoute> adjacent;
    adjacent.emplace_back(cut(2,"first"),grid);
    adjacent.emplace_back(cut(4,"second"),grid);
    NegotiationCosts costs(grid.node_count());
    for (const auto& route:adjacent) route.account(costs,1);
    Congestion conflict(grid,costs,adjacent);
    require(conflict.sites.size()==2 && conflict.pairs==1,"foreign VIA0 spacing in negotiated demand");
    bool refused=false;
    try {verify_negotiated_routes(grid,{cut(2,"first"),cut(4,"second")});}
    catch (const std::logic_error&) {refused=true;}
    require(refused,"final spacing check independent of historical costs");
    adjacent[1].account(costs,-1);
    auto k=grid.index({4,4,2});
    costs.present=2;
    ++costs.history[k];
    require(costs.price(k,4)==24,"base times historical and present costs");
}
}
int main() {check_grid();check_cut_spacing();check_upper_branches();check_feedback();check_negotiation();std::cout<<"PASS rows 2-4 layers M2-M5, mirror, mask halo, rip-up, model exclusion, negotiated routing\n";}
