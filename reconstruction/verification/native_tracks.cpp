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
        require(legal_m1_length(m1.top-m1.bottom) && !legal_m1_length(224) &&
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
    Rectangle a{32,255,0,0,400,40},b{32,255,0,560,400,600};
    require(track_conflict(a,b),"M2 forbidden parallel spacing");
    b.mask=256;
    require(!track_conflict(a,b),"independent mask phase");
}
// Each wall occupies every lower metal. A real A* branch and its cuts
// must cross the wall on the configured last layer, in its legal direction.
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
}
int main() {check_grid();check_upper_branches();check_feedback();std::cout<<"PASS rows 2-4 layers M2-M5, mirror, mask halo, rip-up, model exclusion\n";}
