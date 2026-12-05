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
void check_pode_opening() {
    Placement p{{},{},6};
    Fet n{"n","a","D","b","VSS",false,2};
    Fet f{"p","c","D","d","VDD",true,2};
    for (int receiver:{0,1}) {
        p.n={{n,2,false,1-receiver},{n,0,false,receiver}};
        p.p={{f,0,false,receiver}};
        p.extend_pode=true;
        auto cuts=gate_windows(p,2);
        int axis=x(3),stop=height+(receiver ? 256:-256);
        require(cuts.stops[receiver].at(axis)==stop,"double PODE has a local cutoff");
        require(cuts[0].empty() && cuts[2].empty(),"keep both exterior CPO rails");
        RowGeometry g;
        for (int r=0;r<2;++r) {
            RowGeometry local;draw(local,row_view(p,r),{});
            append_device_row(g,local,r,cuts);
        }
        auto spans=conducting_spans(g,17,axis);
        require(spans==std::vector<Span>{{16,stop-16},{stop+16,944}},
                "cutoff terminates the extended PO inside the receiving row");
        NetRoute gate{"D",{{0,(receiver ? 16:6)*18,0,3}},{},{0,0,-1}};
        require(gate_domains_ok(g,p,{gate}),"extended MP has one functional owner");
        gate.name="wrong";
        require(!gate_domains_ok(g,p,{gate}),"a contact may not borrow another gate");
        gate.name="D";
        gate.terminals.front().y=(receiver ? 18:4)*18;
        require(!gate_domains_ok(g,p,{gate}),"reject MP beyond cutoff");
        p.p.clear();
        require(!gate_windows(p,2).stops[receiver].count(axis),"one marked PODE band is insufficient");
    }
}
void check_dummy_pode() {
    Placement p{{},{},20};
    Fet n{"n","a","D","b","VSS",false,2};
    Fet f{"p","c","D","d","VDD",true,2};
    p.n={{n,0,false,0},{n,4,false,1}};
    p.p={{f,0,false,0}};
    p.extend_pode=true;
    auto row=row_view(p,0);
    RowGeometry local;
    draw(local,row,{});
    std::string reason;
    budget_od(local,row,reason);
    const int axis=x(5);
    require(std::count_if(local.boxes.begin(),local.boxes.end(),[&](Rectangle b){
        return b.layer==206 && b.mask==28 && (b.left+b.right)/2==axis;
    })==2,"both dummy OD bands have PODE at the receiving axis");
    require(!gate_windows(p,2).stops[0].count(axis),"dummy fill PODE must stay isolated");
}
void check_native_contacts() {
    Placement placed{{},{},6};
    Fet f{"n","a","D","b","VSS",false,2};
    placed.n={{f,0,false,0},{f,0,false,1}};
    auto windows=gate_windows(placed,2);
    require(windows[1]==std::vector<int>{x(1)},"open only common gate column");
    RowGeometry whole;
    for (int r=0;r<2;++r) {
        RowGeometry local;draw(local,row_view(placed,r),{});
        append_device_row(whole,local,r,windows);
    }
    auto po=conducting_spans(whole,17,x(1));
    require(po.size()==1 && po[0]==Span{16,944},"common PO crosses only internal CPO");
    require(conducting_spans(whole,17,x(3)).size()==2,"adjacent column remains cut");
    auto tied=placed;
    for (auto& device:tied.n) device.fet.source=device.fet.drain="VSS";
    Cell input{"two_row_gate",{"D"},{}};
    Config cfg{};
    cfg.technology="tsmc7-h240-p57-svt";cfg.rows=2;cfg.cpp=57;cfg.negotiated_routing=false;
    auto routes=route_whole(input,tied,cfg,1,std::chrono::steady_clock::now()+std::chrono::seconds(5));
    auto gate=std::find_if(routes.begin(),routes.end(),[](const NetRoute& n){return n.name=="D";});
    require(gate!=routes.end() && gate->connected && gate->terminals.size()==1,
            "population routes a continuous two-row gate through one physical contact");
    SatRoute sat;
    auto recovered=route_whole(input,tied,cfg,1,std::chrono::steady_clock::now()+std::chrono::seconds(20),&sat);
    require(sat.status==SatStatus::Sat && recovered.size()==1 && recovered.front().name=="D" &&
            recovered.front().pin.z==3 && !recovered.front().terminals.empty() && sat.rows.size()==2,
            "live SAT bridge returns rooted contacts, pin and cut plans");
    auto expired=route_whole(input,tied,cfg,1,std::chrono::steady_clock::now(),&sat);
    require(sat.status==SatStatus::Timeout && expired.empty() && sat.rows.empty(),
            "expired solver budget returns no native route or cuts");
    placed.n[1].fet.gate="B";
    require(gate_windows(placed,2)[1].empty(),"different gates must stay isolated");
    require(mp_clear(whole,x(1),200) && !mp_clear(whole,x(1),120),"gate landing alongside effective MD");
    NetRoute md{"a",{{0,4*18,0,0}},{},{0,0,-1}};
    require(!terminal_geometry_ok(whole,{md}),"CMD removed nominal inner MD (net014)");
    md.terminals[0].y=2*18;
    require(terminal_geometry_ok(whole,{md}),"outer MD connects to active device");
    NetRoute l{"a",{},{},{0,0,-1}},r{"b",{},{},{0,0,-1}};
    for (int t:{2,6}) for (auto item:{std::make_pair(&l,14),std::make_pair(&r,16)}) {
        Point a{0,t*18,1,item.second},b=a;b.z=2;item.first->edges.emplace_back(a,b);
    }
    auto plan=native_cuts({&l,&r},2280);
    require(!plan.violations && plan.cuts.size()==2 && plan.cuts[0].center==plan.cuts[1].center,
            "two tracks share a 160 nm CM0");
    require(plan.via_shift(14,2)==-5 && plan.via_shift(16,2)==5,"outward 2.5 nm VIA0 offsets");
    int center=plan.cuts[0].center;
    require(center-(x(14)-5)==62 && (x(16)+5)-center==62,"31 nm cut to real via center");
    auto pad=footprint(4,2,3,2280,960);
    require(pad.bottom==40 && pad.top==320,"inward 140 nm bottom M1 pad");
    require(contact_conflict(20,73) && !contact_conflict(20,74),"37 nm contact clearance boundary");
}
// Check the archive gate on actual rectangles (integer coordinates are 0.5 nm).
void check_native_boundaries() {
    // FA1D2 and LHSNQD2 on the same row origin: measured cut centres
    // include the lateral cuts shared with FILL16/FILL32.
    require(!cm0b_seam_ok({1368,1539,1710},{1482,1653,1824}),"252 nm CM0B seam");
    require(cm0b_seam_ok({912,1083,1254},{1482,1653,1824}),"official separated groups");
    require(!cm0b_boundary_ok({1368,1539},1710),"shared right edge completes group");
    require(cm0b_boundary_ok({600,771},1710),"85.5 nm interior pair permitted");
    auto legal = [](const RowGeometry& g) { return native_metal_edges_ok(g,2280,2); };
    for (int rows:{2,3,4}) for (int mask:{255,256}) {
        RowGeometry exact;
        exact.box(32,mask,116,240,2280-116,280);
        require(native_metal_edges_ok(exact,2280,rows),"58 nm clearance on both M2 ends");
        for (bool left:{true,false}) {
            auto bad=exact;
            if (left) --bad.boxes[0].left; else ++bad.boxes[0].right;
            require(!native_metal_edges_ok(bad,2280,rows),"57.5 nm M2 side clearance");
        }
        for (int c:{0,36})
            require(m2_inside_sides(footprint(c,2,5,2280,rows*height),2280),"inset grid M2");
    }
    auto stem = [](RowGeometry& g,int x,int bottom) {
        g.box(31,256,x-37,bottom,x+37,bottom+280);
    };
    RowGeometry low;
    stem(low,114,40);
    for (int layer:{51,159}) {
        auto via=low;
        via.box(layer,250,94,100,134,140);
        require(legal(via),"30 nm M1 end enclosure");
        --via.boxes.back().bottom;
        require(!legal(via),"29.5 nm M1 end enclosure");
        via.boxes.back()={layer,250,94,20,134,60};
        require(!legal(via),"via on outer track");
    }
    auto outside=low;
    --outside.boxes.front().bottom;
    require(!legal(outside),"19.5 nm to boundary");
    for (int col:{114,2280-114}) {
        auto seam=low;
        stem(seam,col,960);
        require(native_metal_edges_ok(seam,2280,3),"120 nm same-column or mirrored top-to-bottom seam");
        ++seam.boxes.back().bottom; ++seam.boxes.back().top;
        require(!native_metal_edges_ok(seam,2280,3),"119.5 nm mirrored seam");
    }
    auto cuts = [](std::vector<int> tracks) {
        NetRoute a{"A",{},{},{0,0,-1}},b{"B",{},{},{0,0,-1}};
        // Two forced cuts 85.5 nm apart: columns 4/6 and 7/9.
        for (int t:tracks) for (auto [col,net]:std::vector<std::pair<int,NetRoute*>>{{4,&a},{6,&b},{7,&b},{9,&a}}) {
            Point site{0,t*18,1,col};net->edges.emplace_back(site,site);
        }
        return native_cuts({&a,&b},2280);
    };
    require(!cuts({2,6}).violations,"paired long B cuts at 85.5 nm");
    require(cuts({2}).violations && cuts({4,8}).violations,"85.5 nm forbidden for short B and long A");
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
int main() {check_pode_opening();check_dummy_pode();check_native_boundaries();check_native_contacts();check_grid();check_cut_spacing();check_upper_branches();check_feedback();check_negotiation();std::cout<<"PASS rows 2-4 layers M2-M5, mirror, mask halo, rip-up, model exclusion, negotiated routing\n";}
