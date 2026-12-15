// Inspect the same internal grid and occupation bits used by Population.
#include "routing/detail.hpp"
#include "routing/escape.hpp"
#include "routing/fitness.hpp"
#include "routing/release.hpp"
#include <random>
// Exercise the generator's private device drawing path with the real router.
#define MGEN_TEST_DRAW_DEVICES
#include "tech/tsmc7/multirow.cpp"
#undef MGEN_TEST_DRAW_DEVICES
#include "tech/tsmc7/sat_router.hpp"
#include "tech/tsmc7/single_row_geometry.hpp"
#include "model_pool.hpp"
#include <iostream>
#include <fstream>
#include <csignal>
#include <cerrno>
#include <unistd.h>

namespace {
using namespace stdgen;
using namespace stdgen::routing_detail;
using namespace stdgen::n7;
void require(bool condition,const char* error) {if (!condition) throw std::runtime_error(error);}
void check_spacing_bounds() {
    // Compare to a complete scan, including deferred PO-domain pairs and
    // VIA0 shift alternatives. Exercise both edge slides and both mask phases.
    for (int rows:{2,4,8}) for (bool shifts:{false,true}) {
        Tracks grid(16,rows,2);
        grid.variable_via0=shifts;
        auto po=std::make_shared<std::set<std::pair<int,int>>>();
        po->emplace(grid.index({1,2,0}),grid.index({1,grid.top-2,0}));
        po->emplace(grid.index({1,2,0}),grid.index({15,2,0}));
        grid.cpo_pairs=po;
        for (int z=0;z<=5;++z) {
            if (shifts && z!=2) continue;
            for (int col=0;col<=grid.last;++col) for (int t=0;t<=grid.top;++t) {
                Node a{col,t,z};
                for (auto rel:{NetRelation::Same,NetRelation::Different}) {
                    const auto& actual=grid.halo(a,rel);
                    size_t count=0;
                    for (int c=0;c<=grid.last;++c) for (int r=0;r<=grid.top;++r) {
                        Node b{c,r,z};
                        if (!grid.geometry_conflict(a,b,rel)) continue;
                        ++count;
                        require(std::find(actual.begin(),actual.end(),grid.index(b))!=actual.end(),
                                "spacing halo lost a conflict");
                    }
                    require(actual.size()==count,"spacing halo contains a duplicate or extra conflict");
                }
            }
        }
    }
}
void check_single_row_stems() {
    Placement p{{},{},16};
    RowGeometry g;
    draw(g,p,{});
    Cell cell{"ports",{"input","output"},{}};
    std::vector<NetRoute> routes;
    for (int i=0;i<2;++i) {
        int col=4+2*i, axis=x(col), cy=y(2+2*i);
        g.box(31,m1_mask(col),axis-37,cy-100,axis+37,cy+100);
        g.box(159,250,axis-20,cy-20,axis+20,cy+20);
        g.text(202,cell.pins[i],axis,cy,31);
        Point contact{28*col,18*(2+2*i),0,col};
        auto pin=contact;pin.z=3;
        routes.push_back({cell.pins[i],{contact},{},pin,true});
    }
    auto legal=legalize_single_row_stems(g,cell,width(p),routes);
    require(legal.has_value(),"failed to separate diagonal VIA0s on continuous M0");
    std::vector<Rectangle> cuts;
    for (auto b:legal->boxes) if (b.layer==159) cuts.push_back(b);
    require(cuts.size()==2 && native_metal_edges_ok(*legal,width(p),1),
            "single-row output retained a VIA0 halo conflict");
    std::string reason;
    require(pin_windows(*legal,cell,width(p),1,reason),"single-row output lacks two port entries");
    cell.pins.push_back("unconnected");
    require(!legalize_single_row_stems(g,cell,width(p),routes),"accepted a port without metal");
}
void check_cancellation() {
    using namespace std::chrono;
    Tracks grid(10,2);
    std::atomic<bool> cancel{false};
    grid.cancel=&cancel;
    require(!grid.expired(),"uncancelled grid with unlimited deadline");
    cancel.store(true);
    require(grid.expired(),"cancel expires grid with unlimited deadline");
    grid.physical_rows=0;
    require(grid.expired(),"cancel also expires a nonphysical grid");

    Placement p{{},{},8};
    Tracks resources(last_column(p),2);
    auto graph=sat_grid(resources,{{"port",{{{2,2,0}}},true,{}}},p);
    auto before=Clock::now();
    auto result=solve_sat(SatGrid{},before+seconds(5),&cancel);
    require(result.status==SatStatus::Timeout && result.detail=="cancelled" &&
            Clock::now()-before<seconds(1),"already cancelled SAT must return immediately");

    // Observe this test thread's actual worker group. Stop it so a fast solver
    // cannot finish on its own and be mistaken for a successful cancellation.
    cancel.store(false);
    pid_t worker=-1;
    auto flipped=Clock::time_point::max();
    const auto deadline=Clock::now()+seconds(5);
    const auto children="/proc/self/task/"+std::to_string(getpid())+"/children";
    std::thread trigger([&] {
        while (Clock::now()<deadline) {
            pid_t pid;
            std::string name;
            if (std::ifstream(children)>>pid &&
                std::ifstream("/proc/"+std::to_string(pid)+"/comm")>>name &&
                name.rfind("python",0)==0 && getpgid(pid)==pid && kill(pid,SIGSTOP)==0) {
                worker=pid;
                flipped=Clock::now();
                cancel.store(true);
                return;
            }
            std::this_thread::sleep_for(milliseconds(1));
        }
    });
    result=solve_sat(graph,deadline,&cancel);
    const auto returned=Clock::now();
    trigger.join();
    require(worker>0 && result.status==SatStatus::Timeout && result.detail=="cancelled",
            "cancel a running SAT child before its deadline");
    require(returned>=flipped && returned-flipped<seconds(1),"prompt active worker cancellation");
    require(kill(worker,0)==-1 && errno==ESRCH,"cancelled SAT child must be killed and reaped");
}
void check_contact_reachability() {
    // The router's fast feasibility path must agree with the contour
    // constructor, including both bridge phases and boundary penalties.
    std::mt19937 rng(1937);
    for (int last:{0,2,4,6,12,30,124}) for (int sample=0;sample<512;++sample) {
        const int bridge=sample%2==0 ? -1 : 2*int(rng()%(last/2+1));
        std::vector<std::vector<int>> sites(last+1);
        NetRoute net{};
        for (int c=0;c<=last;++c) for (int t:{2,4,6,8}) if (rng()%8==0) {
            sites[c].push_back(t);
            net.terminals.push_back({0,t*18,0,c});
        }
        int col=rng()%(last+1),track=(rng()&1) ? 4:6;
        net.terminals.push_back({0,track*18,0,col});
        bool expected=!contact_window({&net},last,bridge).conflicts;
        require(reachable_contact_window(sites,last,bridge,col,track)==expected,
                "trial contact feasibility must agree with CMD contour construction");
    }
}

void check_fast_route_equivalence() {
    constexpr auto option="STDGEN_ESCAPE_ROUTING";
    const char* prior=std::getenv(option);
    const std::optional<std::string> saved=prior ? std::optional<std::string>(prior):std::nullopt;
    std::mt19937 rng(723);
    int successes=0;
    for (int trial=0;trial<96;++trial) {
        // Alternate grid sizes to exercise thread-local A* scratch reuse.
        Placement layout{{},{},trial%2 ? 24:12};
        layout.plan_contacts=true;
        const int last=last_column(layout);
        Tracks grid(last,2,2);
        Job job{"tree",{{{2,2,0}},{{5,2,0},{5,4,0}},{{last-1,8,0}},{{last-4,14,0}}},false,{}};
        make_spanning_tree(job);
        for (const auto& group:job.contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
        for (int t=0;t<=grid.top;++t) for (int c=0;c<=last;++c) for (int z=1;z<grid.levels;++z)
            if (rng()%40<unsigned(trial%6)) Tracks::mark(grid.blocked,grid.index({c,t,z}));
        auto signature=[&](const char* mode) {
            setenv(option,mode,1);
            grid.contacts.initialize(layout,2,grid.deadline);
            auto route=route_job(grid,job,{0,1,2});
            std::vector<std::array<int,3>> path;
            if (route) for (const auto& branch:route->paths) {
                path.push_back({-1,-1,-1});
                for (auto p:branch) path.push_back({p.col,p.y,p.z});
            }
            return path;
        };
        auto reference=signature("0");
        successes+=!reference.empty();
        require(reference==signature("fast"),"sparse A* and M0 exit preflight changed route");
    }
    if (saved) setenv(option,saved->c_str(),1);
    else unsetenv(option);
    require(successes && successes<96,"equivalence test needs both reachable and blocked trees");
}

void check_shifted_tree() {
    Tracks grid(18,2,2);
    auto at=[&](int col,int z){return grid.physical({col,4,z});};
    NetRoute tree{"wire",{at(4,0),at(10,0)},{},at(10,3),true};
    tree.edges.emplace_back(at(4,0),at(4,1));
    for (int x=4;x<10;++x) tree.edges.emplace_back(at(x,1),at(x+1,1));
    for (int z=0;z<3;++z) tree.edges.emplace_back(at(10,z),at(10,z+1));
    tree.paths={{at(4,0),at(4,1),at(5,1)}};
    auto target=[](int left,int right) {
        return Job{"wire",{{{left,4,0}},{{right,4,0}}},true,{}};
    };
    require(!translate_tree(tree,target(4,10),18),"unnecessary relocation");
    require(!translate_tree(tree,target(2,10),18),"partial landing match");
    require(!translate_tree(tree,target(3,9),18),"half-pitch shift");
    require(!translate_tree(tree,target(6,12),10),"out-of-bounds route");
    require(tree.pin.col==10 && tree.terminals.front().col==4 &&
            tree.edges.front().first.col==4 && tree.paths.front().back().col==5,"failed move mutated route");
    auto job=target(2,8);
    job.contacts.front().push_back({6,4,0});
    require(translate_tree(tree,job,18) && connected_on_placement(tree,job) &&
            tree.pin.col==8 && tree.pin.x==at(8,3).x && tree.paths.front().back().col==3,
            "whole-CPP migration lost pin, path or landing");
    require(translate_tree(tree,target(6,12),18) && tree.pin.col==12,"positive shift failed");
    tree.edges.emplace_back(at(15,1),at(16,1));
    require(!translate_tree(tree,target(4,10),18) && tree.pin.col==12,"detached branch migrated");
}

void check_transformed_donors() {
    // Two contact stacks connected through M0 (and a small M1 jog when
    // their tracks differ). The expired grid only permits donor replay.
    enum class Obstacle { None, FixedVia, MissingAccess };
    auto replay=[](int last,int shift,int cap,bool reflect=false,int row=0,Obstacle problem=Obstacle::None) {
        Tracks grid(last,row+2,cap);
        grid.variable_via0=true;
        const int span=cap==2 ? 8:4;
        const int step=reflect ? -1:1;
        const int left=reflect ? shift+span:shift,right=left+step*span;
        const int lo=12*row+4,hi=cap==2 ? lo+2:lo;
        NetRoute donor{"tile",{},{},{0,0,-1},true};
        auto edge=[&](Node a,Node b){donor.edges.emplace_back(grid.physical(a),grid.physical(b));};
        auto tower=[&](int col,int track) {
            donor.terminals.push_back(grid.physical({col,track,0}));
            for (int z=0;z<2*cap+1;++z) edge({col,track,z},{col,track,z+1});
        };
        tower(left,lo);
        tower(right,hi);
        for (int c=left;c!=right;c+=step) edge({c,lo,1},{c+step,lo,1});
        if (hi!=lo) {
            edge({right,lo,1},{right,lo,2});
            edge({right,lo,2},{right,lo,3});
            for (int t=lo;t<hi;++t) edge({right,t,3},{right,t+1,3});
        }
        Job job{"tile",{{{left,lo,0}},{{right,hi,0}}},false,{{0,1}}};
        if (problem==Obstacle::FixedVia) Tracks::mark(grid.blocked,grid.index({left,lo,4}));
        if (problem==Obstacle::MissingAccess) {
            job.external=true;
            donor.pin=grid.physical({left,lo,3});
        }
        require(connected_on_placement(donor,job),"tile donor fixture must be electrically connected");
        grid.deadline=Config::Clock::now();
        placement::RouteConflict feedback;
        std::vector<NetRoute> prior{donor};
        auto routes=run_population(grid,{job},1,true,nullptr,RouteEffort::Local,&feedback,&prior);
        require(routes.size()==1 && routes.front().connected==bool(feedback.inherited),"stale route survived rejection");
        return feedback.inherited;
    };
    require(replay(8,0,2)==1 && replay(8,0,2,true,2)==1,"lost legal clipped M2 pads or row-pair mirror");
    // The two M2 ends slide inward on the narrower tile. Widening and
    // shifting by one CPP changes the horizontal corner gap from -52 to
    // 88 half-nm and exposes a violation on the two adjacent tracks.
    require(!replay(12,2,2),"translation exposed illegal same-tree M2 corners");
    // A CPP shift changes VIA2 center spacing from 264 to 176 half-nm.
    require(replay(12,0,3)==1 && !replay(12,2,3),"VIA2 spacing changed on snapped M3 axes");
    require(!replay(8,0,2,false,0,Obstacle::FixedVia),"fixed obstacle on a transferred via");
    require(!replay(8,0,2,false,0,Obstacle::MissingAccess),"transferred pin needs two access windows");
    require(!replay(6,0,2),"donor from a wider source exceeds target grid");
}

void check_dynamic_tree() {
    Placement placement{{},{},22};
    Tracks grid(last_column(placement),2,2);
    grid.contacts.initialize(placement,2,grid.deadline);
    // Isolate two M0 tracks. The distant diffusion is continuous and has
    // a landing in each corridor. The nearest pair alone cannot connect.
    for (int t=0;t<=grid.top;++t) for (int c=0;c<=grid.last;++c)
        Tracks::mark(grid.blocked,grid.index({c,t,2}));
    Job job{"tree",{{{2,2,0}},{{4,8,0}},{{18,2,0},{18,8,0}}},false,{}};
    make_spanning_tree(job);
    require(job.spanning_tree.front()==std::make_pair(size_t(0),size_t(1)),"obstacle cuts first MST edge");
    for (const auto& group:job.contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
    auto pair=job;
    pair.contacts.resize(2);
    pair.spanning_tree.resize(1);
    require(!route_job(grid,pair,{0}),"static first pair has no metal crossing");
    CutRows rows(2);
    unsigned intercepts=0;
    BranchCutCheck check{rows,0,width(placement),intercepts,{},0,nullptr};
    auto net=route_job(grid,job,{0,1},&check);
    require(net && net->paths.size()==2 && net->terminals.size()==4 && net->pin.z==-1,
            "dynamic tree must join both tracks through the equivalent landings");
    require(net->paths.front().front().col==2 && net->paths.front().back().col==18 &&
            net->paths.back().front().col==18 && net->paths.back().back().col==4,
            "start at constrained group zero, then grow from the reached diffusion");
    verify_negotiated_routes(grid,{*net});
    record_cut_route(rows,*net,0);
    require(row_witness(rows[0],0,width(placement)).empty(),"tree cut domains");
    std::set<std::pair<Node,Node>> edges;
    auto node=[](Point p){return Node{p.col,p.y/18,p.z};};
    for (const auto& path:net->paths) for (size_t k=1;k<path.size();++k) {
        Node a=node(path[k-1]),b=node(path[k]);
        edges.emplace(std::min(a,b),std::max(a,b));
    }
    require(net->edges.size()==edges.size(),"each committed path segment has one edge");
    for (const auto& [a,b]:net->edges) require(edges.count({node(a),node(b)}),"edge belongs to a branch");

    Job trunk{"trunk",{{{2,4,0},{2,6,0},{2,8,0}},{{18,4,0}},{{8,4,0},{10,4,0}}},false,{}};
    make_spanning_tree(trunk);
    for (const auto& group:trunk.contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
    for (int t:{6,8}) Tracks::mark(grid.blocked,grid.index({2,t,0}));
    auto tee=route_job(grid,trunk,{0,1},&check);
    require(tee && tee->paths.size()==2 && tee->paths[0].front().col==2 && tee->paths[0].back().col==18,
            "root choice counts live landings even when the raw group is larger");
    require(tee->paths[1].size()==2 && tee->paths[1].front().z==1 && tee->paths[1].back().z==0,
            "third terminal taps the interior of the committed M0 trunk");
    verify_negotiated_routes(grid,{*tee});

    Job overlap{"overlap",{{{2,4,0}},{{2,4,0}}},false,{}};
    make_spanning_tree(overlap);
    auto common=route_job(grid,overlap,{0},&check);
    require(common && common->terminals.size()==1 && common->edges.size()==1 &&
            common->edges.front().first.z==0 && common->edges.front().second.z==1,
            "coincident group endpoints reserve both the contact and its pad");
}

void check_channel_pressure() {
    // Two nets have identical height and length. Moving one by a CPP
    // takes it off the contested vertical axis without changing HPWL.
    Job up{"up",{{{2,2,0}},{{2,14,0}}},false,{{0,1}}};
    Job next{"next",{{{4,2,0}},{{4,14,0}}},false,{{0,1}}};
    const auto unit=channel_pressure({up});
    require(unit>0 && channel_pressure({up,next})==2*unit &&
            channel_pressure({up,up})>2*unit,"M1 boundary overload not distinguished");
    auto fork=up;
    fork.contacts.push_back({{2,16,0}});
    fork.spanning_tree.emplace_back(0,2);
    require(channel_pressure({fork})==unit,"one net charged twice for a shared trunk");
    Job across{"across",{{{2,2,0}},{{8,2,0}}},false,{{0,1}}};
    auto run=channel_pressure({across});
    require(run>0 && channel_pressure(std::vector<Job>(4,across))==4*run &&
            channel_pressure(std::vector<Job>(5,across))>5*run,"wrong M0 row capacity");
    Job pin{"pin",{{{2,2,0}}},true,{{0,1}},{8,2,7}};
    require(channel_pressure({pin})==run,"virtual port branch omitted");
    Job diagonal{"bend",{{{2,2,0}},{{8,14,0}}},false,{{0,1}}};
    require(channel_pressure({diagonal})==run+unit,"L projections charged twice");
}

void check_forest_fitness() {
    RowGeometry shapes;
    shapes.box(31,255,0,120,74,400);
    shapes.box(31,255,0,0,74,200);
    shapes.box(31,255,0,450,74,650);
    shapes.box(32,256,100,80,468,120);
    shapes.box(32,256,120,80,488,120);
    shapes.box(32,256,120,80,488,120);
    shapes.box(32,255,120,160,488,200);
    shapes.box(51,250,140,80,180,120);
    const auto span=wiring_span(shapes);
    require(span.m1==600 && span.upper==756 && span.cost()==2112,"overlapping pads or distinct tracks mispriced");
    require(upper_edge_cost(1,2,true)==0 && upper_edge_cost(3,3,false)==0 &&
            upper_edge_cost(3,3,true)>0 && upper_edge_cost(4,5,false)==upper_edge_cost(5,4,true) &&
            upper_edge_cost(5,5,true)>upper_edge_cost(3,3,true),"upper-metal costs penalized access");
    for (size_t total:{1,4,32,512}) {
        const double invalid=forest_fitness(total,total,0,1000);
        require(forest_fitness(total,0,0,0)>0 && forest_fitness(total,total,1000000,0)>=2 &&
                invalid<2 && invalid>forest_fitness(total,total-1,0,0),
                "only complete legal forests may trigger early success");
        for (size_t i=1;i<total;++i)
            require(forest_fitness(total,i,1000000,0,1000)>forest_fitness(total,i-1,0,0) &&
                    forest_fitness(total,i,0,0)>forest_fitness(total,i,1,0) &&
                    forest_fitness(total,i,10,0,1)>forest_fitness(total,i,1,0,2),
                    "tie break displaced a connected job or lost wire and terminal ordering");
    }
    Tracks grid(18,2,2);
    std::vector<Job> jobs;
    for (int t:{2,4,6,8}) {
        Job job{std::to_string(t),{{{2,t,0}},{{14,t,0}}},false,{}};
        make_spanning_tree(job);
        for (const auto& group:job.contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
        if (t!=2) Tracks::mark(grid.blocked,grid.index({2,t,0}));
        jobs.push_back(job);
    }
    require(run_population(grid,{},1,true).empty(),"empty job list");
    // A valid detour needs M1 until the destination also has a landing
    // on the source track. The edit must release just this tree and use M0.
    {
        Tracks open(18,2,2);
        Job bend{"bend",{{{2,4,0}},{{14,8,0}}},false,{}};
        make_spanning_tree(bend);
        for (const auto& group:bend.contacts)
            for (Node n:group) Tracks::mark(open.devices,open.index(n));
        auto long_path=route_job(open,bend,{0});
        require(long_path.has_value(),"cannot construct detour");
        std::vector<NetRoute> prior{*long_path};
        bend.contacts.back().push_back({14,4,0});
        Tracks::mark(open.devices,open.index({14,4,0}));
        auto shorter=run_population(open,{bend},1,true,nullptr,RouteEffort::Shorten,nullptr,&prior);
        require(shorter.size()==1 && shorter.front().connected &&
                shorter.front().edges.size()<prior.front().edges.size() &&
                prior.front().edges.size()==long_path->edges.size(),"detour not shortened or donor modified");
        verify_negotiated_routes(open,shorter);
    }
    auto old=route_job(grid,jobs.front(),{0});
    require(old.has_value(),"missing control donor");
    std::vector<NetRoute> empty,valid{*old},stale=valid;
    stale[0].name=jobs[1].name; // terminals no longer match
    placement::RouteConflict replay;
    require(run_population(grid,jobs,1,true,nullptr,RouteEffort::Replay,&replay,&valid).empty() &&
            replay.inherited==1 && replay.missing==3 && replay.sites.size()==6 &&
            replay.sites.front().sealed,"replay omitted unbound contacts");
    require(run_population(grid,jobs,1,true,nullptr,RouteEffort::Shorten,nullptr,&valid).empty() &&
            run_population(grid,{jobs.front()},1,true,nullptr,RouteEffort::Shorten,nullptr,&stale).empty() &&
            run_population(grid,{jobs.front()},1,true,nullptr,RouteEffort::Shorten,nullptr,&valid).empty(),
            "shortening returned a partial, stale or unchanged forest");
    for (auto effort:{RouteEffort::Local,RouteEffort::Explore,RouteEffort::Screen,RouteEffort::Deep}) {
        for (auto prior:std::array<const std::vector<NetRoute>*,4>{nullptr,&empty,&stale,&valid}) {
            placement::RouteConflict feedback;
            auto routes=run_population(grid,jobs,1,true,nullptr,effort,&feedback,prior);
            require(routes.size()==4 && routes.front().connected && feedback.missing==3 &&
                    feedback.inherited==size_t(prior==&valid),"empty history displaced the only routable job");
        }
    }
    Tracks::mark(grid.blocked,grid.index({2,2,0}));
    auto none=run_population(grid,jobs,1,true,nullptr,RouteEffort::Screen,nullptr,&valid);
    require(none.size()==jobs.size() && std::none_of(none.begin(),none.end(),
            [](const NetRoute& r){return r.connected;}),"all-zero generation or stale donor");
}

void check_corridor_search() {
    Tracks grid(18,2,2);
    std::vector<int> costs(grid.node_count());
    price_access_group(grid,{{5,4,0}},costs);
    require(costs[grid.index({4,4,3})]==12 && costs[grid.index({6,4,3})]==12,
            "a gate has two distinct first M1 exits");
    Tracks::mark(grid.blocked,grid.index({4,4,2}));
    std::fill(costs.begin(),costs.end(),0);
    price_access_group(grid,{{5,4,0},{6,4,0}},costs);
    require(!costs[grid.index({4,4,3})] && costs[grid.index({6,4,3})]==24 &&
            costs[grid.index({5,4,1})]>0,"coincident reachable exits share one scarcity price");

    // Two parallel M0 corridors with open endpoints. A tree using the
    // interior of the shorter corridor can be displaced, or avoided.
    for (int t=0;t<=grid.top;++t) for (int c=0;c<=grid.last;++c)
        Tracks::mark(grid.blocked,grid.index({c,t,2}));
    Job flexible{"load",{{{2,4,0},{2,8,0}},{{12,4,0},{14,8,0}}},false,{}};
    make_spanning_tree(flexible);
    for (const auto& group:flexible.contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
    auto direct=route_job(grid,flexible,{0});
    require(direct && direct->terminals.front().y==4*18,"control uses the shorter M0 corridor");
    Tracks::Bits crossing(grid.blocked.size());
    grid.mark_keepout(crossing,{8,4,1});
    std::fill(costs.begin(),costs.end(),0);
    add_corridor_prices(crossing,costs);
    auto priced=grid;
    priced.cut_prices=&costs;
    auto detour=route_job(priced,flexible,{0});
    require(detour && detour->terminals.front().y==8*18,"soft interior conflict steers the insertion probe");
    auto fixed=flexible;
    for (auto& group:fixed.contacts) group.resize(1);
    require(route_job(priced,fixed,{0}).has_value(),"a priced obstacle may be displaced");
    Job spanning{"across",{{{0,4,0}},{{18,4,0}}},false,{}};
    make_spanning_tree(spanning);
    auto population_grid=grid;
    auto both=run_population(population_grid,{flexible,spanning},7,true);
    require(both.size()==2 && both[0].connected && both[1].connected &&
            both[0].terminals.front().y==8*18,"compatible replacement trees on both corridors");
    verify_negotiated_routes(population_grid,both);
    // The imported lower tree seals the long corridor. The local repair
    // must move its owner to the upper corridor to insert the spanning net.
    std::vector<NetRoute> prior{*direct};
    placement::RouteConflict repair_stats;
    auto repaired=run_population(population_grid,{flexible,spanning},7,true,nullptr,RouteEffort::Local,&repair_stats,&prior);
    require(!repair_stats.inherited && !repair_stats.missing,
            "incompatible lower donor counted as inherited after a fresh successful route");
    auto preserved=run_population(population_grid,{flexible,spanning},7,true,nullptr,RouteEffort::Local,&repair_stats,&both);
    require(preserved.size()==2 && repair_stats.inherited==both.size() && !repair_stats.missing,
            "unchanged compatible forest lost inherited trees");
    auto expired=population_grid;
    expired.deadline=Clock::now();
    bool exhausted=false;
    auto unstarted=run_population(expired,{flexible,spanning},7,true,&exhausted,RouteEffort::Deep,&repair_stats);
    require(!exhausted && unstarted.size()==2 && repair_stats.missing==2 &&
            !unstarted[0].connected && !unstarted[1].connected,"empty seed batch must report every job open");
    auto inherited=run_population(expired,{flexible,spanning},7,true,&exhausted,RouteEffort::Deep,&repair_stats,&both);
    require(!exhausted && inherited.size()==2 && repair_stats.inherited==2 && !repair_stats.missing,
            "empty seed batch discarded a verified prior forest");
    Tracks channel(18,1);
    channel.deadline=Clock::now();
    placement::RouteConflict channel_stats;
    auto cold=run_population(channel,{flexible,spanning},7,true,&exhausted,RouteEffort::Deep,&channel_stats,&both);
    require(!exhausted && cold.size()==2 && !channel_stats.inherited &&
            !cold[0].connected && !cold[1].connected,"channel replayed physical-row trees without cut tables");
    require(repaired.size()==2 && repaired[0].connected && repaired[1].connected &&
            repaired[0].terminals.front().y==8*18,"local forest failed to reopen an occupied corridor");
    verify_negotiated_routes(population_grid,repaired);
    // Two metal branches met through a shared diffusion in the old layout.
    // All four endpoints still exist after the device move splits that group.
    auto left=grid.physical({2,4,0}),middle=grid.physical({4,4,0});
    auto split=grid.physical({8,4,0}),right=grid.physical({10,4,0});
    NetRoute joined{"junction",{left,middle,split,right},{{left,middle},{split,right}},{0,0,-1},true};
    Job shared{"junction",{{{2,4,0}},{{4,4,0},{8,4,0}},{{10,4,0}}},false,{}};
    require(connected_on_placement(joined,shared),"lost unchanged implicit diffusion");
    shared.contacts[1].pop_back();
    shared.contacts.push_back({{8,4,0}});
    require(covers_contacts(joined,shared) && !connected_on_placement(joined,shared),"stale implicit diffusion inherited");
    grid.reserve(Tracks::Bits(crossing.size()),crossing);
    require(!route_job(grid,fixed,{0}),"replay retains the actual obstacle");

    Job multi{"trunk",{{{2,8,0}},{{12,8,0}},{{16,8,0}}},false,{{0,1},{1,2}}};
    for (const auto& group:multi.contacts) Tracks::mark(grid.devices,grid.index(group.front()));
    auto constrained=route_job(grid,multi,{0,1});
    auto nearest=route_job(grid,multi,{1,0});
    require(constrained && nearest && constrained->paths.front().front().col==2 &&
            nearest->paths.front().front().col==12 && nearest->paths.front().back().col==16,
            "seeded nearest-terminal growth starts at the alternate trunk endpoint");
}

std::string route_bytes(const std::vector<NetRoute>& routes) {
    std::ostringstream out;
    auto point=[&](Point p){out<<'('<<p.x<<','<<p.y<<','<<p.z<<','<<p.col<<')';};
    for (const auto& n:routes) {
        out<<n.name<<' '<<n.connected;point(n.pin);
        for (Point t:n.terminals) point(t);
        out<<'|';
        for (const auto& [a,b]:n.edges) {point(a);point(b);}
        for (const auto& path:n.paths) {out<<'/';for (Point p:path) point(p);}
        out<<'\n';
    }
    return out.str();
}

void check_order_recovery() {
    // Only the lower track spans the entire cell. The inner net can use
    // either track, but has fewer contact choices and a shorter lower tree.
    Tracks grid(30,2,2);
    for (int t=0;t<=grid.top;++t) for (int c=0;c<=grid.last;++c)
        Tracks::mark(grid.blocked,grid.index({c,t,2}));
    std::vector<Job> jobs{
        {"inner",{{{8,4,0},{6,8,0}},{{20,4,0},{22,8,0}}},false,{}},
        {"span",{{{0,4,0},{1,4,0},{2,4,0}},{{28,4,0},{29,4,0},{30,4,0}}},false,{}}
    };
    for (auto& job:jobs) {
        make_spanning_tree(job);
        for (const auto& group:job.contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
    }
    auto construct=[&](NetOrder policy) {
        auto tracks=grid;
        std::vector<size_t> order{1,0};
        policy.apply(order,tracks,jobs,{0,0});
        std::vector<size_t> missing;
        for (auto i:order) {
            std::vector<int> costs(tracks.node_count());
            if (i==order.front()) for (const auto& group:jobs[order.back()].contacts)
                price_access_group(tracks,group,costs);
            tracks.landing_cost=&costs;
            auto path=route_job(tracks,jobs[i],{0});
            if (!path) {missing.push_back(i);continue;}
            NegotiatedRoute tree(*path,tracks);
            Tracks::Bits occupied(tracks.occupied.size()),blocked(occupied.size());
            for (auto n:tree.used) Tracks::mark(occupied,tracks.index(n));
            for (auto k:tree.keepout) Tracks::mark(blocked,k);
            tracks.reserve(occupied,blocked);
        }
        return missing;
    };
    const auto missing=construct({});
    require(missing==std::vector<size_t>{1},"global scarcity consumes the only spanning corridor");
    for (unsigned slot:{0,1,2,3})
        require(construct(recovery_order(slot,0,missing)).empty(),"fresh or promoted order escapes greedy deadlock");
    const char* previous=std::getenv("STDGEN_ROUTE_THREADS");
    const std::optional<std::string> saved=previous ? std::optional<std::string>(previous) : std::nullopt;
    auto run=[&](const char* threads) {
        setenv("STDGEN_ROUTE_THREADS",threads,1);
        auto routes=run_population(grid,jobs,1,true,nullptr,RouteEffort::Explore);
        require(routes.size()==2 && routes[0].connected && routes[1].connected,"GA completes both corridors");
        verify_negotiated_routes(grid,routes);
        return route_bytes(routes);
    };
    auto serial=run("1");
    require(serial==run("4"),"corridor recovery must replay byte for byte");
    if (saved) setenv("STDGEN_ROUTE_THREADS",saved->c_str(),1);
    else unsetenv("STDGEN_ROUTE_THREADS");
}

void check_alternate_landing_owner() {
    // The short lower corridor has an immovable owner. The second owner can
    // move to a spare track, but only if the open net gets the middle one first.
    Tracks grid(30,2,2);
    for (int t=0;t<=grid.top;++t) for (int c=0;c<=grid.last;++c)
        Tracks::mark(grid.blocked,grid.index({c,t,2}));
    std::vector<Job> jobs{
        {"fixed",{{{2,2,0}},{{26,2,0}}},false,{}},
        {"flex",{{{2,8,0},{0,16,0}},{{26,8,0},{28,16,0}}},false,{}},
        {"open",{{{10,2,0},{6,8,0}},{{14,2,0},{20,8,0}}},false,{}}
    };
    for (auto& job:jobs) {
        make_spanning_tree(job);
        for (const auto& group:job.contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
    }
    auto fixed=route_job(grid,jobs[0],{0});
    auto flex=route_job(grid,jobs[1],{0});
    require(fixed && flex && flex->terminals.front().y==8*18,"control requires occupied lower and middle corridors");
    std::vector<NetRoute> prior{*fixed,*flex};
    placement::RouteConflict stats;
    auto result=run_population(grid,jobs,1,true,nullptr,RouteEffort::Local,&stats,&prior);
    require(stats.inherited==2 && !stats.missing && result.size()==3 &&
            result[1].terminals.front().y==16*18 && result[2].terminals.front().y==8*18,
            "landing release skipped the second owner");
    verify_negotiated_routes(grid,result);
}

void check_joint_release() {
    // One group has a cheap but disjoint removal. The second choice reuses
    // both owners needed by later groups and wins only after taking unions.
    auto plans=release::combine({{1},{2,3}},{{2,3}});
    require(plans==release::Plans{{2,3}} && release::combine(plans,{{4,5}}).empty(),
            "release ordering did not eliminate redundant or oversized sets");
    std::optional<std::string> saved;
    if (auto value=std::getenv("STDGEN_JOINT_RELEASE")) saved=value;
    // M0 only. The short corridor has a fixed owner. The long corridor
    // needs both left and right evicted, each with a separate escape track.
    for (bool movable:{false,true}) {
        Tracks grid(46,2,2);
        for (int t=0;t<=grid.top;++t) for (int c=0;c<=grid.last;++c)
            Tracks::mark(grid.blocked,grid.index({c,t,2}));
        if (!movable) {
            Tracks::mark(grid.blocked,grid.index({10,16,1}));
            Tracks::mark(grid.blocked,grid.index({34,20,1}));
        }
        std::vector<Job> jobs{
            {"fixed",{{{2,2,0}},{{42,2,0}}},false,{}},
            {"left",{{{2,8,0},{0,16,0}},{{16,8,0},{18,16,0}}},false,{}},
            {"right",{{{26,8,0},{24,20,0}},{{42,8,0},{44,20,0}}},false,{}},
            {"open",{{{18,2,0},{6,8,0}},{{22,2,0},{38,8,0}}},false,{}}
        };
        std::vector<NetRoute> prior;
        for (auto& job:jobs) {
            make_spanning_tree(job);
            for (const auto& group:job.contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
            if (&job!=&jobs.back()) prior.push_back(route_job(grid,job,{0}).value());
        }
        auto run=[&](const char* mode) {
            setenv("STDGEN_JOINT_RELEASE",mode,1);
            placement::RouteConflict stats;
            auto result=run_population(grid,jobs,1,true,nullptr,RouteEffort::Local,&stats,&prior);
            require(stats.inherited==3 && result.size()==4,"missing initial forest");
            verify_negotiated_routes(grid,result);
            std::vector<int> tracks;
            for (const auto& r:result) tracks.push_back(r.connected ? r.terminals.front().y/18 : 0);
            return tracks;
        };
        auto control=run("0");
        require(std::count(control.begin(),control.end(),0)==1,"single removal closed two blocked groups");
        require(run("1")== (movable ? std::vector<int>{2,16,20,8}:control),
                "joint release failed to close or to roll back its transaction");
    }
    if (saved) setenv("STDGEN_JOINT_RELEASE",saved->c_str(),1);
    else unsetenv("STDGEN_JOINT_RELEASE");

    Tracks stranded(12,2,2);
    BranchFailures failures;
    stranded.failures=&failures;
    Job blocked{"unreachable",{{{2,2,0}},{{10,6,0}}},false,{}};
    make_spanning_tree(blocked);
    for (const auto& group:blocked.contacts) for (Node n:group) Tracks::mark(stranded.devices,stranded.index(n));
    for (int x=0;x<=stranded.last;x+=2) Tracks::mark(stranded.blocked,stranded.index({x,6,2}));
    require(!route_job(stranded,blocked,{0}),"stranded M0 segment connected across tracks");
    if (escape_mode()!=EscapeMode::Original)
        require(failures.edges.count({"unreachable",0,1,"no-m1-exit"}),"missing M1 exit diagnosis");
}

void check_screen_effort() {
    Config cfg{};
    Placement p{{},{},8};
    for (int rows:{1,2,3,4}) for (bool sat:{false,true}) {
        cfg.rows=rows;
        cfg.sat_fallback=sat;
        for (bool packed:{false,true}) for (bool negotiated:{false,true}) {
            p.packed_rows=packed;
            cfg.negotiated_routing=negotiated;
            const auto plain=rows>1 && packed && !negotiated ? RouteEffort::Explore : RouteEffort::Screen;
            p.plan_contacts=false;
            for (bool extended:{false,true}) {
                p.extend_pode=extended;
                require(screen_effort(p,cfg)==plain,"plain contact variant effort");
            }
            p.plan_contacts=true;
            p.extend_pode=false;
            require(screen_effort(p,cfg)==(sat ? RouteEffort::Screen : plain),"planned initial variant effort");
            p.extend_pode=true;
            require(screen_effort(p,cfg)==RouteEffort::Screen,"fully flexible variant effort");
        }
    }

    cfg.rows=3;
    cfg.sat_fallback=true;
    cfg.negotiated_routing=false;
    p.packed_rows=true;
    p.extend_pode=false;
    Tracks grid(last_column(p),cfg.rows);
    Job open{"open",{{{0,2,0}},{{6,2,0}}},false,{}};
    make_spanning_tree(open);
    Tracks::mark(grid.blocked,grid.index({0,2,0}));
    for (bool planned:{false,true}) {
        p.plan_contacts=planned;
        for (bool expired:{false,true}) {
            grid.deadline=expired ? Clock::now() : Clock::time_point::max();
            bool exhausted=false;
            auto routes=run_population(grid,{open},1,true,&exhausted,screen_effort(p,cfg));
            require(routes.size()==1 && !routes.front().connected && exhausted==!expired,
                    "only a completed disconnected population budget qualifies for SAT retry");
        }
    }
}

void check_parallel_tiers() {
    check_screen_effort();
    Placement p{{},{},8};
    for (int r:{0,1}) for (int col:{0,6}) for (bool high:{false,true}) {
        const char* rail=high ? "VDD":"VSS";
        (high?p.p:p.n).push_back({{high?"p":"n",rail,col==0?"a":"b",rail,rail,high,2},col,false,r});
    }
    Cell cell{"fixture",{"a","b"},{}};
    Config cfg{};cfg.rows=2;cfg.negotiated_routing=false;
    bool rejected=false;
    const auto prepared=prepare_row_route(cell,p,cfg,rejected);
    require(prepared && !rejected,"pressure fixture must admit both rows");
    require(!contention_budget(p,cfg,*prepared,Clock::now(),nullptr),
            "expired forecast must not change the screen budget");
    auto slice=contention_budget(p,cfg,*prepared,Clock::now()+std::chrono::seconds(1),nullptr);
    require(slice && slice->count()>=300 && slice->count()<=2400,"bounded complete pressure forecast");
    const auto prior=std::getenv("STDGEN_ROUTE_THREADS");
    const std::optional<std::string> saved=prior ? std::optional<std::string>(prior):std::nullopt;
    auto run=[&](const char* threads,RouteEffort effort) {
        setenv("STDGEN_ROUTE_THREADS",threads,1);
        auto routes=route_whole(cell,p,cfg,1,Clock::now()+std::chrono::seconds(5),
                                nullptr,nullptr,nullptr,{},nullptr,effort);
        require(routes.size()==2 && routes[0].connected && routes[1].connected,"both GA pins routed");
        Tracks grid(last_column(p),2);
        verify_negotiated_routes(grid,routes);
        RowGeometry g;
        require(draw_devices(g,p,cfg,routes),"color, contact and cut acceptance");
        for (const auto& endpoint:cpo_endpoints(g,p)) require(!endpoint.violated(),"CPO.R.7");
        draw_routing(g,p,cfg,routes);
        g=shape_pin_stems(g,width(p),2);
        std::string reason;
        require(pin_windows(g,cell,width(p),2,reason) && separate_rails_ok(g,p,2,reason) &&
                legal_m1_stripes(g) && native_metal_edges_ok(g,width(p),2),"pin, rail and metal acceptance");
        return route_bytes(routes);
    };
    auto first=run("4",RouteEffort::Screen);
    // A negotiated forest is a donor only. Its pins must pass the same
    // population replay, cut assignment and printed checks as a cold start.
    run("1",RouteEffort::Compete);
    run("4",RouteEffort::Compete);
    require(first==run("4",RouteEffort::Screen) && first==run("1",RouteEffort::Screen),
            "all route fields replay across slots and worker counts");
    auto quick=run("4",RouteEffort::Explore);
    require(quick==run("1",RouteEffort::Explore) &&
            route_budget(RouteEffort::Explore).population<route_budget(RouteEffort::Screen).population &&
            route_budget(RouteEffort::Explore).generations<route_budget(RouteEffort::Screen).generations,
            "placement exploration has a shorter deterministic population screen");
    run("4",RouteEffort::Deep);
    if (saved) setenv("STDGEN_ROUTE_THREADS",saved->c_str(),1);
    else unsetenv("STDGEN_ROUTE_THREADS");

    using namespace std::chrono;
    auto now=Clock::now();
    DeepRouteBudget budget(60);
    require(!budget.begin(p,3,false,now,now+seconds(60)) && !budget.begin(p,0,false,now,now+seconds(60)),
            "escalate only near misses or pin-access rejections");
    require(budget.begin(p,0,true,now,now+seconds(60))==now+seconds(24),"40 percent deep cap");
    p.plan_contacts=true;
    require(!budget.begin(p,1,false,now,now+seconds(60)),"deduplicate placement across contact modes");
    budget.charge(seconds(23));
    p.width+=2;
    require(budget.begin(p,2,false,now,now+seconds(60))==now+seconds(1),"charge actual deep time");
    budget.charge(seconds(1));
    p.width+=2;
    require(!budget.begin(p,1,false,now,now+seconds(60)),"exhausted deep budget");
    if (std::thread::hardware_concurrency()>=3) {
        DeepRouteBudget parallel(180,3);
        for (int shift:{0,2,4}) {
            auto layout=p;
            for (auto* band:{&layout.n,&layout.p})
                for (auto& device:*band) if (device.row==1) device.x+=shift;
            require(parallel.begin(layout,1,false,now,now+seconds(180))==now+seconds(6),
                    "same-width workers can reserve independent deep slices");
            parallel.charge(seconds(6));
        }
    }
    DeepRouteBudget unlimited(0);
    for (int i=0;i<12;++i) {
        ++p.width;
        auto cap=i ? seconds(45):seconds(2);
        require(unlimited.begin(p,1,false,now,now+(i ? seconds(90):cap))==now+cap,"deep deadline cap");
    }
    ++p.width;
    require(!unlimited.begin(p,1,false,now,now+seconds(90)),"maximum deep escalations");
    Tracks blocked(10,2);
    Job impossible{"open",{{{0,2,0}},{{6,2,0}}},false,{}};
    make_spanning_tree(impossible);
    Tracks::mark(blocked.blocked,blocked.index({0,2,0}));
    blocked.deadline=Clock::now()+milliseconds(20);
    bool exhausted=false;
    auto partial=run_population(blocked,{impossible},1,true,&exhausted,RouteEffort::Deep);
    require(partial.size()==1 && !partial.front().connected && !exhausted &&
            Clock::now()<blocked.deadline+seconds(1),"deadline interrupts a deep search cleanly");
}

void check_population_contact_coloring() {
    Placement p{{},{},2};
    p.plan_contacts=true;
    Config cfg{};cfg.rows=2;
    Tracks grid(last_column(p),cfg.rows,2);
    std::vector<Job> jobs;
    for (bool high:{false,true}) {
        std::string net=high ? "upper":"lower";
        (high?p.p:p.n).push_back({{net,net,"gate",net,high?"VDD":"VSS",high,2},0,false,0});
        int t=high?6:2;
        jobs.push_back({net,{{{0,t,1}},{{2,t,1}}},false,{}});
        make_spanning_tree(jobs.back());
        for (int c:{0,2}) Tracks::mark(grid.devices,grid.index({c,t,0}));
    }
    auto routes=run_population(grid,jobs,1,true);
    require(routes.size()==2 && routes[0].connected && routes[1].connected,"four routed MD contacts");
    // Every pair of these four holes conflicts on the same mask. Even
    // moving one MD to VG leaves a triangle on VD.
    RowGeometry g;
    require(!p.extend_pode && draw_devices(g,p,cfg,routes),"exact population contact coloring");
    for (int mask:{250,270}) {
        auto count=std::count_if(g.boxes.begin(),g.boxes.end(),[&](const Rectangle& b){
            return b.layer==179 && b.mask==mask && b.right-b.left==32;
        });
        require(count==2,"four mutually conflicting MD contacts require two on each family");
    }
    // Without the planned upper MD extension, the same colored contacts
    // miss the printed diffusion conductor.
    auto unextended=p;
    unextended.plan_contacts=false;
    RowGeometry missed_md;
    require(!draw_devices(missed_md,unextended,cfg,routes),"reject an unenclosed MD contact");
    // A central MP conflicts with all four MDs and needs a fifth color.
    routes.push_back({"gate",{grid.physical({1,4,0})},{},{0,0,-1}});
    RowGeometry illegal;
    require(!draw_devices(illegal,p,cfg,routes),"five mutually conflicting signal holes must fail");
    std::cout<<"Population contact coloring passed (four holes legal, five rejected)\n";
}

// Keep each net on its own M0 track. Both alternatives are reachable, and
// no VIA0, pin-window, or CM0 separation can rule out the nearer landing.
void check_contact_reselection() {
    Placement p{{},{},16};
    p.plan_contacts=true;
    Tracks grid(last_column(p),2,2);
    grid.devices_layout=&p;
    for (int t=0;t<=grid.top;++t) for (int c=0;c<=grid.last;++c)
        Tracks::mark(grid.blocked,grid.index({c,t,2}));
    auto used=[](const NetRoute& net,Node n) {
        return std::any_of(net.terminals.begin(),net.terminals.end(),[&](auto pt){
            return pt.col==n.col && pt.y==18*n.track;
        });
    };
    auto connected=[](const auto& routes){
        return std::all_of(routes.begin(),routes.end(),[](const auto& n){return n.connected;});
    };
    // On the mirrored row, lower and upper MD extensions in consecutive
    // columns cannot coexist. Two empty columns permit the contour to turn.
    const int low=global_track(1,4),high=global_track(1,6);
    std::vector<Job> md={{"lower",{{{0,low,0}},{{2,low,0}}},false,{}},
                         {"upper",{{{4,high,0},{16,high,0}},{{8,high,0}}},false,{}}};
    for (auto& j:md) make_spanning_tree(j);
    auto routed=run_population(grid,md,1,true);
    require(connected(routed) && used(routed.back(),{16,high,0}) && !used(routed.back(),{4,high,0}),
            "population must reselect the mirrored inner MD landing");
    auto local=device_access(routed,1);
    require(!contact_window({&local[0],&local[1]},grid.last,-1).conflicts,"routed MD contour");
    local[1].terminals.push_back({0,18*6,0,4});
    require(contact_window({&local[0],&local[1]},grid.last,-1).conflicts,"forbidden MD contour");

    md.back().contacts[0].pop_back();
    require(!connected(run_population(grid,md,1,true)),"population must reject the forced MD contour");

    std::vector<Job> clique={{"bottom",{{{0,2,0}},{{2,2,0}}},false,{}},
                             {"top",{{{0,6,0}},{{2,6,0}}},false,{}},
                             {"gate",{{{1,4,0},{13,4,0}},{{5,4,0}}},false,{}}};
    for (auto& j:clique) make_spanning_tree(j);
    auto writer_colors=[&](const std::vector<NetRoute>& routes){
        auto row=row_view(p,0);
        GateSites sites;
        for (const auto& net:device_access(routes,0)) for (auto pt:net.terminals)
            sites.emplace_back(pt.col,pt.y/18);
        return color_signal_contacts(GateContext(row),sites,row,false);
    };
    auto alternative=[&](const auto& routes){
        return connected(routes) && used(routes.back(),{13,4,0}) && !used(routes.back(),{1,4,0}) && writer_colors(routes);
    };
    require(alternative(run_population(grid,clique,1,true)),"population must avoid the fifth clique contact");
    auto solve=[&](const std::vector<Job>& jobs){
        auto resources=grid;
        return solve_sat(sat_grid(resources,jobs,p),std::chrono::steady_clock::now()+std::chrono::seconds(15));
    };
    auto sat=solve(clique);
    require(sat.status==SatStatus::Sat && alternative(sat.tracks),"SAT must select the four-colorable alternative");
    clique.back().contacts[0].pop_back();
    require(solve(clique).status==SatStatus::Unsat,"SAT must reject five mutually conflicting mandatory contacts");
    auto physical=grid;
    physical.devices_layout=nullptr;
    auto forced=run_population(physical,clique,1,true);
    require(connected(forced),"five-clique control must route without coloring");
    auto nets=device_access(forced,0);
    require(contacts_clear(p,nets) && !contact_window({&nets[0],&nets[1],&nets[2]},grid.last,-1).conflicts,
            "five-clique control must pass contact spacing and MD contour");
    require(!connected(run_population(grid,clique,1,true)),"population must reject the forced fifth contact");
    // Two adjacent VSS contacts merge with the facing rail at a vertical
    // seam. These three signals need a VG between them even though no VG
    // choice survives all of the writer's neighboring rail scenarios.
    p.n.push_back({{"n","VSS","g","VSS","VSS",false,2},0,false,0});
    const GateContext context(row_view(p,0));
    const GateSites triangle={{0,4},{0,8},{2,4}};
    bool isolated=false;
    for (int mask=0;mask<8;++mask) {
        GateSites vg;
        std::vector<GateVia> vd;
        for (int i=0;i<3;++i) {
            auto [c,t]=triangle[i];
            if (mask&(1<<i)) vg.emplace_back(c,t);
            else vd.push_back({x(c),y(t),16,16});
        }
        if (!vg_bipartite(vd)) continue;
        isolated|=context.valid(vg,false);
        require(!context.valid(vg),"no seam-safe VG family for the forced triangle");
    }
    require(isolated,"triangle admits four colors in the isolated row");
    std::vector<Job> seam={{"inner",{{{0,4,0}},{{2,4,0}}},false,{}},
                           {"outer",{{{0,8,0}},{{8,8,0}}},false,{}}};
    for (auto& j:seam) make_spanning_tree(j);
    require(solve(seam).status==SatStatus::Unsat,"SAT must enforce vertical VG seam interactions");
    require(!connected(run_population(grid,seam,1,true)),"population must enforce VG seams");
    seam.back().contacts[0].push_back({14,8,0});
    auto seam_sat=solve(seam);
    require(seam_sat.status==SatStatus::Sat && used(seam_sat.tracks.back(),{14,8,0}) && writer_colors(seam_sat.tracks),
            "SAT must admit the seam-safe landing");
    auto seam_pop=run_population(grid,seam,1,true);
    require(connected(seam_pop) && used(seam_pop.back(),{14,8,0}) && writer_colors(seam_pop),"population must admit the seam-safe landing");
    std::cout<<"Mirrored MD, five-contact clique and vertical rail seam landing tests passed\n";
}

void check_interface_tree() {
    Tracks grid(20,4,2);
    Job job{"wire",{{{8,4,0}},{{8,28,0}}},false,{}};
    make_spanning_tree(job);
    auto segment=[&](int track) {
        auto p=[&](int z){return grid.physical({8,track,z});};
        NetRoute r{"wire",{p(0)},{},p(3),true,{}};
        for (int i=0;i<3;++i) r.edges.emplace_back(p(i),p(i+1));
        return r;
    };
    auto bottom=segment(4),top=segment(28);
    auto close=segment(10);
    auto pair=std::vector<NetRoute>{bottom,close};
    require(!join_m1_tips(pair),"never bridge separate owners");
    auto& one=pair.front();
    one.edges.insert(one.edges.end(),close.edges.begin(),close.edges.end());
    pair.pop_back();
    require(join_m1_tips(pair) && one.paths.back().size()==7,"close same-net M1 tip spacing");
    require(!join_m1_tips(pair),"M1 tip repair must be idempotent");
    auto joint=join_subtrees(grid,job,{&bottom,&top});
    require(joint && joint->pin.z<0 && connected_on_placement(*joint,job),"join two local ports into an internal tree");
    require(bottom.pin.z==3 && top.pin.z==3,"donor was changed during joining");
    job.external=true;
    joint=join_subtrees(grid,job,{&bottom,&top});
    require(joint && joint->pin.z==3 && connected_on_placement(*joint,job),"one parent pin after joining");
    // Isolate the local M1 stubs, leaving only M0 across the gap.
    Tracks channel(20,4,2);
    for (int col=0;col<=channel.last;++col) for (int track=0;track<=channel.top;++track) {
        for (int z:{4,5}) Tracks::mark(channel.blocked,channel.index({col,track,z}));
        if (track!=4) Tracks::mark(channel.blocked,channel.index({col,track,3}));
    }
    Job lateral{"wire",{{{8,4,0}},{{16,4,0}}},false,{}};
    make_spanning_tree(lateral);
    auto right=bottom;
    auto translate=[](Point& a){a.col+=8;a.x+=8*(n7::pitch/4);};
    translate(right.pin);
    translate(right.terminals.front());
    for (auto& [a,b]:right.edges) {translate(a);translate(b);}
    auto linked=join_subtrees(channel,lateral,{&bottom,&right});
    require(linked && connected_on_placement(*linked,lateral),"M0 must join separated local stubs");
    Tracks::mark(channel.blocked,channel.index({12,4,1}));
    require(!join_subtrees(channel,lateral,{&bottom,&right}),"cannot join through blocked M0");
    auto broken=job;
    broken.contacts[0][0].col=10;
    require(!join_subtrees(grid,broken,{&bottom,&top}),"stitch lost a compulsory contact");
    Tracks::mark(grid.blocked,grid.index({8,28,3}));
    require(!join_subtrees(grid,job,{&bottom,&top}),"cannot use blocked donor metal");
}

void check_population_pin_windows() {
    Placement p{{},{},28};
    Config cfg{};cfg.rows=2;
    Tracks grid(last_column(p),cfg.rows);
    Job pin{"port",{{{12,4,0}}},true,{}};
    Job jumper{"jumper",{{{2,6,0}},{{24,6,0}}},false,{}};
    for (auto* job:{&pin,&jumper}) {
        make_spanning_tree(*job);
        for (const auto& group:job->contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
    }
    for (int c=0;c<=grid.last;++c) for (int t=0;t<=grid.top;++t) {
        bool end=c==2 || c==24;
        if (!(end && t==6) && !(c==12 && t==4)) Tracks::mark(grid.blocked,grid.index({c,t,1}));
        if (!end && !(c==12 && t>=4 && t<=6)) Tracks::mark(grid.blocked,grid.index({c,t,3}));
        if (!end || t!=6) Tracks::mark(grid.blocked,grid.index({c,t,4}));
        if (t!=6) Tracks::mark(grid.blocked,grid.index({c,t,5}));
    }
    const Cell cell{"fixture",{pin.name},{}};
    auto audit=[&](const std::vector<NetRoute>& routes) {
        RowGeometry raw;
        draw_routing(raw,p,cfg,routes);
        std::string reason;
        return pin_windows(raw,cell,width(p),cfg.rows,reason);
    };
    auto one=run_population(grid,{pin},1,true);
    require(one.size()==1 && one[0].connected && audit(one),"raw population pin has two printed windows");
    verify_negotiated_routes(grid,one);
    auto stub=grid;
    for (int t:{5,6}) Tracks::mark(stub.blocked,stub.index({12,t,3}));
    require(!route_job(stub,pin,{0}),"refuse an isolated 100 nm external stub");
    // Open an M0 escape to another M1 column after the nearest stem fails.
    for (int c=13;c<=16;++c) {
        auto k=stub.index({c,4,1});
        stub.blocked[k/64]&=~(uint64_t(1)<<(k%64));
    }
    for (int t=4;t<=6;++t) {
        auto k=stub.index({16,t,3});
        stub.blocked[k/64]&=~(uint64_t(1)<<(k%64));
    }
    auto alternate=route_job(stub,pin,{0});
    require(alternate && alternate->pin.col==16 && audit({*alternate}),"select another legal M1 column");

    auto reserve=[&](Tracks& trial,const NetRoute& route,bool check) {
        Tracks::Bits occupied(trial.occupied.size()),blocked(occupied);
        for (const auto& edge:route.edges) for (auto pt:{edge.first,edge.second}) {
            Node n{pt.col,pt.y/18,pt.z};
            Tracks::mark(occupied,trial.index(n));
            trial.mark_keepout(blocked,n);
        }
        if (check && !trial.accept_pin_access(route,occupied)) return false;
        trial.reserve(occupied,blocked);
        return true;
    };
    auto control=grid;
    reserve(control,one[0],false);
    auto crossing=route_job(control,jumper,{0});
    require(crossing && !audit({one[0],*crossing}),"M2 crossing consumes the second window");
    verify_negotiated_routes(grid,{one[0],*crossing});
    auto protected_grid=grid;
    require(reserve(protected_grid,one[0],true) && !route_job(protected_grid,jumper,{0}),
            "A* rejects the forced jumper over a committed pin");
    require(!reserve(protected_grid,*crossing,true),"crossover rejects a jumper over an inherited pin");
    auto reversed=grid;
    require(reserve(reversed,*crossing,true) && !reserve(reversed,one[0],true) && !route_job(reversed,pin,{0}),
            "pin selection and crossover count previously committed M2");

    // On a three-window stem compare each grid obstacle against the writer,
    // including colored VIA1 plus its uncolored copy and inward-slid M2.
    Tracks tall(grid.last,cfg.rows);
    NetRoute stem{pin.name,{},{},tall.physical({12,4,3})};
    for (int t=4;t<8;++t) stem.edges.emplace_back(tall.physical({12,t,3}),tall.physical({12,t+1,3}));
    require(reserve(tall,stem,true),"register three-window stem");
    tall.protect_pins(tall.occupied);
    for (int c=0;c<=tall.last;++c) for (int t=0;t<=tall.top;t+=2) for (int z:{4,5}) {
        Node node{c,t,z};
        Point pt=tall.physical(node);
        NetRoute obstacle{jumper.name,{},{{pt,pt}},{0,0,-1}};
        require(Tracks::has(tall.blocked,tall.index(node))==!audit({stem,obstacle}),
                "A* VIA1 and M2 exclusions agree with printed access");
    }
    NetRoute pair{jumper.name,{},{},{0,0,-1}};
    for (int t:{4,8}) {
        auto pt=tall.physical({12,t,5});
        require(!Tracks::has(tall.blocked,tall.index({12,t,5})),"one spare window may be consumed");
        pair.edges.emplace_back(pt,pt);
    }
    require(!audit({stem,pair}) && !reserve(tall,pair,true),"joint loss of two out of three windows");

    // Give the second net one longer crossing outside the port's windows.
    auto open=[&](Node n) {
        auto i=grid.index(n);
        grid.blocked[i/64]&=~(uint64_t(1)<<(i%64));
    };
    for (int c=0;c<=grid.last;++c) open({c,12,5});
    for (int c:{2,24}) open({c,12,4});
    grid.static_m0_protection=false; // sample both net orders on the isolated M0 landings
    auto both=run_population(grid,{pin,jumper},1,true);
    require(both.size()==2 && both[0].connected && both[1].connected && audit(both),
            "population takes the legal M2 detour with both pin windows intact");
    verify_negotiated_routes(grid,both);
}

void check_window_port_access() {
    Placement p{{},{},2};
    p.n.push_back({{"n0","VSS","g0","active","VSS",false,2},0,false,0});
    p.n.push_back({{"n1","VSS","g1","outer","VSS",false,2},0,false,1});
    p.p.push_back({{"p0","VDD","g0","pnode0","VDD",true,2},0,false,0});
    p.p.push_back({{"p1","VDD","g1","pnode1","VDD",true,2},0,false,1});
    Config cfg{};cfg.rows=2;
    Tracks grid(last_column(p),cfg.rows,2);
    std::vector<Job> jobs={{"outer",{{{2,20,1}}},true,{}},{"active",{{{2,2,1}}},true,{}}};
    for (const auto& job:jobs) {
        auto n=job.contacts.front().front();
        Tracks::mark(grid.devices,grid.index({n.col,n.track,0}));
    }
    for (auto& job:jobs) make_spanning_tree(job);
    // Replay a legacy frozen tree with just a single 100 nm M1 pad.
    // Window repair must still handle routes predating population pin checks.
    NetRoute outer{"outer",{grid.physical({2,20,0})},{},grid.physical({2,20,3})};
    for (int z=0;z<3;++z) outer.edges.emplace_back(grid.physical({2,20,z}),grid.physical({2,20,z+1}));
    std::vector<NetRoute> routes={outer,{"active",{},{},{0,0,-1},false}};
    // Leave the active port one accessible M1 axis with just enough
    // vertical travel to cover two M2 windows.
    for (int c=0;c<=grid.last;++c) for (int t=0;t<12;++t)
        if (c!=2 || t<2 || t>4) Tracks::mark(grid.blocked,grid.index({c,t,3}));
    auto repair=[&](const Tracks& resources) {
        return repair_window(resources,jobs,p,routes,{},std::chrono::steady_clock::now()+std::chrono::seconds(15));
    };
    auto sat=repair(grid);
    if (sat.status!=SatStatus::Sat) throw std::runtime_error("frozen port window: "+sat.detail);
    RowGeometry raw;
    require(draw_devices(raw,p,cfg,sat.tracks,&sat.rows),"draw merged devices with solved cuts");
    draw_routing(raw,p,cfg,sat.tracks);
    std::string detail;
    require(pin_windows(raw,{"fixture",{"active"},{}},width(p),2,detail),"active port has two raw windows");
    const Cell both{"fixture",{"outer","active"},{}};
    require(!pin_windows(raw,both,width(p),2,detail),"unshaped frozen pin must fail the final audit");
    require(pin_windows(shape_pin_stems(raw,width(p),2),both,width(p),2,detail),
            "both merged pins must pass the final audit after shaping");
    // A connected tree with a missing external pin must still be repaired.
    routes[1]=sat.tracks[1];
    routes[1].pin={0,0,-1};
    auto short_stem=grid;
    for (int t:{3,4}) Tracks::mark(short_stem.blocked,short_stem.index({2,t,3}));
    auto denied=repair(short_stem);
    require(denied.status==SatStatus::Unsat && denied.detail.find("core=active")!=std::string::npos,
            "one raw window must be UNSAT for the active port");
    // With the full travel restored, a nearer frozen M1 on the same
    // axis blocks the active stem's second window through its spacing halo.
    jobs[0]={"outer",{{{2,14,1}}},true,{}};
    make_spanning_tree(jobs[0]);
    Tracks::mark(grid.devices,grid.index({2,14,0}));
    auto near=route_job(grid,jobs[0],{0});
    require(near && near->pin.y==14*18,"nearer frozen port landing");
    routes[0]=*near;
    require(repair(grid).status==SatStatus::Unsat,"frozen M1 must still exclude an active stem");
    std::cout<<"Frozen 100 nm port SAT, shaped ports passed, short active port "<<denied.detail<<"\n";
}

void check_floating_fill_gate() {
    Placement p;
    RowGeometry g;
    int axis=x(1);
    g.box(6,0,axis-pitch-8,64,axis+pitch+8,140);
    g.box(17,0,axis-8,0,axis+8,960);
    require(gate_domains_ok(g,p,{}),"isolated FILL3 centre gate");
    g.box(84,2,axis-20,700,axis+20,740);
    require(!gate_domains_ok(g,p,{}),"remote MP biases a FILL3 through the seam");
    g.box(17,11,axis-57,460,axis+57,500);
    require(gate_domains_ok(g,p,{}),"seam CPO isolates the remote contact");
    g.box(17,11,axis-57,80,axis+57,100);
    require(!gate_domains_ok(g,p,{}),"CPO cannot split the FILL3 gate over OD");
}

void check_fill_end_contacts() {
    const int axis=x(3);
    for (int side:{-1,1}) {
        Placement p{{},{},8};
        RowGeometry g;
        g.box(6,0,axis-pitch-8,64,axis+pitch+8,140);
        g.box(17,0,axis-8,0,axis+8,height);
        const int end=axis+side*pitch;
        // A grating across two mirrored rows with no seam cut.
        for (int y0:{0,height}) g.box(17,0,end-8,y0,end+8,y0+height);
        g.box(84,2,end+9,700,end+49,740);
        require(gate_domains_ok(g,p,{}),"isolated single-sided FILL3 or off-axis MP rejected");
        g.box(84,2,end-20,700,end+20,740);
        require(!gate_domains_ok(g,p,{}),"contacted PODE across seam escaped FILL3 check");
        auto active=p;
        active.n.push_back({{"n","d","a","s","VBB",false,2},2,false});
        require(gate_domains_ok(g,active,{}),"one-finger functional OD mistaken for fill");
        g.box(17,11,end-57,460,end+57,500);
        require(gate_domains_ok(g,p,{}),"cut PODE retained a remote MP");
        g.box(84,2,end-20,320,end+20,360);
        require(!gate_domains_ok(g,p,{}),"opposite band MP biases FILL3 edge");
        g.box(17,11,end-57,220,end+57,260);
        require(gate_domains_ok(g,p,{}),"local CPO did not isolate FILL3 edge");
    }
}

void check_in_row_bridge() {
    Placement p{{},{},10};
    p.plan_contacts=true;
    p.signal_bridge_row=1;
    auto add=[&](bool high,int col,const char* left,const char* right) {
        Fet f{"d"+std::to_string(col),left,"G",right,high?"VPP":"VBB",high,2};
        (high?p.p:p.n).push_back({f,col,false,1});
    };
    add(false,0,"lo","n");
    add(false,6,"shared","n");
    add(true,0,"hi","p");
    add(true,2,"p","shared");
    add(true,8,"hi","p");
    auto r=row_view(p,1);
    require(r.md_bridge==4 && r.bridge_source_n==6 && r.bridge_source_p==4,"one-pitch signal strap");
    auto windows=functional_windows(p,2);
    RowGeometry g,local;
    draw(local,r,{});
    append_device_row(g,local,1,windows);
    require(signal_bridges_ok(g,p,2),"mirrored MP and continuous CMD aperture");
    auto missing=r;
    missing.bridge_source_n=10;
    require(!local_signal_bridge_ok(g,p,missing,1),"unowned MP source must reject");

    for (int mask:{20,160}) {
        auto cut=g;
        cut.box(84,mask,x(4)-24,700,x(4)+24,740);
        require(!signal_bridges_ok(cut,p,2),"interrupted MD through CMD/BCMD");
    }
    auto cut=g;
    cut.box(17,11,x(5)-57,866,x(5)+57,898);
    require(!signal_bridges_ok(cut,p,2),"MP must land on conducting PO");
    cut=g;
    cut.box(84,2,x(4)-60,860,x(4)-20,900);
    require(!signal_bridges_ok(cut,p,2),"foreign MP too close to rectangular strap");
    p.p[1].fet.source="different";
    require(row_view(p,1).md_bridge!=4,"different signal owners cannot merge");
    p.p[1].fet.source="VDD";
    p.n[1].fet.drain="VDD";
    require(row_view(p,1).md_bridge!=4,"rail cannot become an in-row signal strap");
}

void check_md_bridge() {
    Placement p{{},{},6};
    for (int r:{0,1}) {
        Fet f{"p"+std::to_string(r),"shared","gate","other"+std::to_string(r),"VDD",true,2};
        p.p.push_back({f,0,false,r});
    }
    auto windows=functional_windows(p,2);
    require(windows.md[1].size()==1 && windows.md[1].at(0)=="shared","facing PMOS diffusion");
    RowGeometry whole;
    for (int r:{0,1}) {
        RowGeometry local;
        draw(local,row_view(p,r),{});
        append_device_row(whole,local,r,windows);
    }
    auto cross=[&](int col) {
        auto spans=conducting_spans(whole,84,x(col));
        return std::any_of(spans.begin(),spans.end(),[](Span s){return s.first<height && height<s.second;});
    };
    require(cross(0) && !cross(2) && md_bridges_ok(whole,p,windows),"signal MD and isolated foreign diffusions");
    for (int layer_mask:{250,270,274}) {
        auto shorted=whole;
        shorted.box(179,layer_mask,x(0)-16,height-16,x(0)+16,height+16);
        require(!md_bridges_ok(shorted,p,windows),"reject a rail contact on signal MD");
    }
    Config cfg{};cfg.rows=2;
    bool rejected=false;
    auto inputs=prepare_row_route(Cell{"fixture",{"shared"},{}},p,cfg,rejected);
    require(bool(inputs),"MD routing inputs");
    const auto& jobs=row_jobs(*inputs);
    auto job=std::find_if(jobs.begin(),jobs.end(),[](const Job& j){return j.name=="shared";});
    require(job!=jobs.end() && job->contacts.size()==1 && job->contacts[0].size()==2,
            "one physical MD terminal with one landing in either row");
    for (auto& d:p.p) d.fet.drain="VDD";
    require(functional_windows(p,2).md[1].empty(),"supply cannot become a signal bridge");
}

void check_gate_tap_rows() {
    Placement p{{},{},4};
    Cell cell{"fixture",{"g"},{}};
    for (int r=0;r<4;++r) {
        Fet f{"p"+std::to_string(r),"d","g","s","VDD",true,2};
        p.p.push_back({f,0,false,r});
        f.name="n"+std::to_string(r);f.bulk="VSS";f.pmos=false;
        p.n.push_back({f,0,false,r});
    }
    Config cfg{};cfg.rows=4;
    for (int limit:{0,1,2,3,4}) {
        cfg.gate_tap_rows=limit;
        bool rejected=false;
        auto inputs=prepare_row_route(cell,p,cfg,rejected);
        require(inputs && !rejected,"multi-tap fixture rejected");
        const auto& jobs=row_jobs(*inputs);
        auto gate=std::find_if(jobs.begin(),jobs.end(),[](const Job& j){return j.name=="g";});
        const int band=limit ? limit : cfg.rows;
        require(gate!=jobs.end() && int(gate->contacts.size())==(cfg.rows+band-1)/band,
                "tap groups must cover every active row including the last partial band");
        require(gate->metal_gate_tree==(band<cfg.rows),"metal tree required only for split access");
        std::set<int> covered;
        for (size_t i=0;i<gate->contacts.size();++i) for (auto site:gate->contacts[i]) {
            require(site.col==1 && site.track/12/band==int(i),"tap outside its gate band");
            covered.insert(site.track/12);
        }
        require(covered.size()==4,"lost legal gate access");
        const auto spans=conducting_spans(row_devices(*inputs),17,x(1));
        require(spans.size()==1 && spans.front().second-spans.front().first>3*height,
                "extra taps must not introduce poly cuts");
    }
    // Two branches touch the same gate at different positions. Logical
    // coverage alone must not make a PO-fed subtree a reusable metal tree.
    Tracks grid(8,2,2);
    auto a=grid.physical({1,4,0}),b=grid.physical({3,4,0});
    auto c=grid.physical({3,16,0}),d=grid.physical({5,16,0});
    NetRoute tree{"g",{a,b,c,d},{{a,b},{c,d}},{0,0,-1},true};
    Job job{"g",{{{1,4,1}},{{3,4,1},{3,16,1}},{{5,16,1}}},false,{}};
    require(connected_on_placement(tree,job),"legacy PO sharing");
    job.metal_gate_tree=true;
    require(!connected_on_placement(tree,job),"multi-tap donor used PO as its only bridge");
    tree.edges.emplace_back(b,c);
    require(connected_on_placement(tree,job),"connected donor rejected");
}

void check_window_repair() {
    Placement p{{},{},22};
    Tracks grid(last_column(p),2,2);
    std::vector<Job> jobs={
        {"A",{{{2,2,1}},{{6,2,1}}},false,{}},
        {"B",{{{2,2,1},{2,8,1}},{{6,2,1},{6,8,1}}},false,{}},
        {"C",{{{12,14,1}},{{14,20,1}}},false,{}},
        {"D",{{{18,14,1}},{{20,14,1}}},false,{}}
    };
    for (auto& job:jobs) {
        make_spanning_tree(job);
        for (auto& group:job.contacts) for (auto n:group)
            Tracks::mark(grid.devices,grid.index({n.col,n.track,0}));
    }
    std::vector<NetRoute> candidate{{"A",{},{},{0,0,-1},false}};
    for (size_t i=1;i<jobs.size();++i) {
        auto old=jobs[i];
        for (auto& group:old.contacts) group.resize(1);
        auto net=route_job(grid,old,{0});
        if (!net) throw std::runtime_error("initial partial route "+old.name);
        candidate.push_back(*net);
    }
    RouteDiagnostics d;
    d.nets["A"].blockers.insert(1);
    auto solved=repair_window(grid,jobs,p,candidate,d,
            std::chrono::steady_clock::now()+std::chrono::seconds(20));
    if (solved.status!=SatStatus::Sat) throw std::runtime_error("window fixture: "+solved.detail);
    require(solved.tracks[0].connected && solved.tracks[1].connected,"joint window repair");
    require(std::all_of(solved.tracks[1].terminals.begin(),solved.tracks[1].terminals.end(),
                       [](Point pt){return pt.y==8*18;}),"B must vacate A's compulsory terminals");
    for (size_t i:{2,3}) {
        auto& old=candidate[i];auto& repaired=solved.tracks[i];
        require(old.edges.size()==repaired.edges.size(),"frozen tree size");
        for (size_t j=0;j<old.edges.size();++j) {
            auto key=[](auto e){return std::make_tuple(e.first.col,e.first.y,e.first.z,e.second.col,e.second.y,e.second.z);};
            require(key(old.edges[j])==key(repaired.edges[j]),"frozen tree changed");
        }
    }
    require(!solved.rows[1].cuts.empty() && solved.rows[1].via_offsets.size()==2,"preserve frozen CM0 and VIA0");
    verify_negotiated_routes(grid,solved.tracks);
    // The left half of the upper M0 stripe has no routed vertex near
    // these terminals, but belongs to C up to its printed cut.
    jobs[0].contacts={{{0,14,1}},{{2,14,1}}};
    auto denied=repair_window(grid,jobs,p,candidate,d,
            std::chrono::steady_clock::now()+std::chrono::seconds(20));
    require(denied.status==SatStatus::Unsat,"frozen M0 interval must exclude foreign terminals");
    solved.tracks[0].edges.push_back(candidate[2].edges.front());
    bool rejected=false;
    try {verify_negotiated_routes(grid,solved.tracks);} catch (const std::logic_error&) {rejected=true;}
    require(rejected,"frozen metal short rejected at merge");
}
void check_cpo_endpoints() {
    RowGeometry g;
    Placement p{};p.width=40;
    auto data=std::filesystem::path(__FILE__).parent_path()/"data/cpo_endpoint_d2.tsv";
    std::ifstream snapshot(data);
    require(bool(snapshot),"missing D2 endpoint fixture");
    char kind;
    while (snapshot>>kind) {
        if (kind=='B') {
            Rectangle b{};snapshot>>b.layer>>b.mask>>b.left>>b.bottom>>b.right>>b.top;
            g.boxes.push_back(b);
        } else {
            Placed d{};snapshot>>d.fet.pmos>>d.row>>d.x>>d.fet.gate;
            (d.fet.pmos?p.p:p.n).push_back(d);
        }
    }
    auto violations=[&]() {
        std::set<int> ends;
        for (const auto& e:cpo_endpoints(g,p)) if (e.violated()) ends.insert(e.axis);
        return ends;
    };
    require(violations()==std::set<int>{285,2223},"printed D2 must fail at 142.5 and 1111.5 nm");
    for (auto band:{&p.n,&p.p}) for (auto& d:*band) if (x(d.x+1)==285) d.fet.gate="common";
    require(violations()==std::set<int>{2223},"proven same gate on both components");
    g.boxes.erase(std::remove_if(g.boxes.begin(),g.boxes.end(),[](auto b){return b.layer==84 && b.mask==2;}),g.boxes.end());
    for (auto band:{&p.n,&p.p}) band->erase(std::remove_if(band->begin(),band->end(),
        [](const Placed& d){return x(d.x+1)==2223;}),band->end());
    g.box(206,28,2215,64,2231,140);
    require(violations().empty(),"PODE endpoint without MP");
    std::cout<<"D2 printed endpoints, same-net exemption and uncontacted PODE passed\n";
}

void check_cpo_alternative() {
    Placement p{};p.width=16;
    Tracks grid(last_column(p),2,2);
    int hi=global_track(1,2);
    const int a=grid.index({3,2,0}),b=grid.index({3,hi,0});
    auto forbidden=std::make_shared<std::set<std::pair<int,int>>>();
    forbidden->emplace(std::minmax(a,b));
    grid.cpo_pairs=forbidden;
    std::vector<Job> jobs={{"low",{{{3,2,0}},{{5,2,0}}},false,{}},
                           {"high",{{{3,hi,0},{7,hi,0}},{{9,hi,0}}},false,{}}};
    for (auto& j:jobs) make_spanning_tree(j);
    auto valid=[&](const std::vector<NetRoute>& routes) {
        bool alternative=false,forbidden_used=false;
        if (routes.size()!=2) return false;
        for (auto& n:routes) {
            if (!n.connected) return false;
            for (auto pt:n.terminals) if (n.name=="high") {
                alternative|=pt.col==7;
                forbidden_used|=pt.col==3;
            }
        }
        return alternative && !forbidden_used;
    };
    require(valid(run_population(grid,jobs,1,true)),"population must use alternate MP");
    auto solve=[&](){return solve_sat(sat_grid(grid,jobs,p),std::chrono::steady_clock::now()+std::chrono::seconds(15));};
    auto sat=solve();
    require(sat.status==SatStatus::Sat && valid(sat.tracks),"SAT must use alternate MP");
    jobs[1].contacts[0].pop_back();
    require(solve().status==SatStatus::Unsat,"mandatory double MP must have no SAT solution");
    std::cout<<"population and SAT alternate MP, mandatory double MP UNSAT passed\n";
}

void check_boundary_cpo_screen() {
    Placement p{};p.width=6;
    Config cfg{};cfg.rows=2;
    Cell cell{"fixture",{},{}};
    for (int r:{0,1}) for (bool high:{false,true}) for (int i=0;i<3;++i) {
        auto prefix=std::to_string(r)+(high?"p":"n");
        auto gate=i==1 ? "shared" : "g"+std::to_string(r)+std::to_string(i);
        auto source=i==2 ? (high?"VDD":"VSS") : prefix+std::to_string(i+1);
        Fet fet{prefix+std::to_string(i),prefix+std::to_string(i),gate,source,high?"VDD":"VSS",high,2};
        cell.devices.push_back(fet);
        if (std::find(cell.pins.begin(),cell.pins.end(),gate)==cell.pins.end()) cell.pins.push_back(gate);
        (high?p.p:p.n).push_back({fet,2*i,false,r});
    }
    auto printed=[&](const GateCuts& cuts) {
        RowGeometry g;
        for (int r:{0,1}) {
            RowGeometry local;auto row=row_view(p,r);draw(local,row,{});
            std::string why;require(budget_od(local,row,why),"fixture needs legal OD");
            append_device_row(g,local,r,cuts);
        }
        return g;
    };
    auto before=printed(functional_windows(p,2));
    auto cuts=gate_windows(p,2);
    require(cuts[1]==std::vector<int>{pitch/2,x(3),width(p)-pitch/2},"both boundaries open onto PODE");
    auto after=printed(cuts);
    require(gate_domains_ok(after,p,{}),"all functional gates retain isolated owners");
    auto noncut=[](const RowGeometry& g) {
        std::multiset<std::array<int,6>> boxes;
        for (auto b:g.boxes) if (b.layer!=17 || b.mask!=11)
            boxes.insert({b.layer,b.mask,b.left,b.bottom,b.right,b.top});
        return boxes;
    };
    require(noncut(before)==noncut(after),"OD, PODE, contacts and full power rails are preserved");
    auto ends=cpo_endpoints(after,p);
    require(std::none_of(ends.begin(),ends.end(),[](const auto& e){return e.different_owners;}),
            "floating boundary opening removes long-cut endpoint");
    bool rejected=false;
    auto inputs=prepare_row_route(cell,p,cfg,rejected);
    require(inputs && !rejected,"screen admits the repaired contour");
    int contacts=0;
    for (const auto& job:row_jobs(*inputs)) for (const auto& group:job.contacts) for (auto node:group) {
        if (!(node.col%2)) continue;
        NetRoute access{job.name,{{0,18*node.track,0,node.col}},{},{0,0,-1}};
        require(gate_domains_ok(after,p,{access}),"prepared MP lands on its functional gate");
        ++contacts;
    }
    require(contacts>0,"fixture exercised functional MP landings");
    for (int edge=0;edge<=cfg.rows;++edge) {
        require(std::any_of(after.boxes.begin(),after.boxes.end(),[&](const auto& b){
            return b.layer==180 && b.mask==255+edge%2 && b.left==0 && b.right==width(p) &&
                   b.bottom<edge*height && edge*height<b.top;
        }),"continuous full-width supply at each row boundary");
    }
    for (auto b:before.boxes) if (b.layer==17 && b.mask==11)
        p.fixed_cpo.push_back({b.left,b.bottom,b.right,b.top});
    require(!prepare_row_route(cell,p,cfg,rejected) && rejected,"fixed mandatory dual MP pruned before population");
    RowGeometry dummy;
    dummy.box(6,0,-8,64,8,140);
    require(!boundary_pode(dummy,0),"unmarked dummy centre cannot be opened");
    dummy.box(206,28,-8,64,8,140);
    require(boundary_pode(dummy,0),"uncontacted island end");
    dummy.box(84,2,-20,62,20,106);
    require(!boundary_pode(dummy,0),"strapped PODE must stay closed");
    std::cout<<"layout CPO screen, two floating boundary apertures and electrical controls passed\n";
}

void check_incremental_cuts() {
    CutRow top;
    add_site(top,{26,8,0,false}); // net44
    add_site(top,{28,8,1,true});  // net76 at (855,300)
    add_site(top,{30,8,2,true});  // sum at (912,300)
    auto conflict=row_witness(top,1,4560);
    require(!conflict.empty(),"incompatible cut/shift combination escaped");
    auto via=std::find_if(conflict.begin(),conflict.end(),[](auto entry){
        return entry.first==1 && entry.second==Node{28,global_track(1,8),2};
    });
    require(via!=conflict.end(),"directed repair must identify the net76 via");
    std::vector<Job> jobs(3);
    jobs[1].contacts={{{28,global_track(1,8),0}}};
    auto victim=cut_victim(conflict,2,{1,2,0},{},jobs);
    require(victim && *victim==*via,"repair selects the foreign via owner and its precise site");
    require(!cut_victim(conflict,2,{0,2,0},{1},jobs),"a protected retry cannot cycle");
    require(!cut_victim({{1,{28,global_track(1,8),1}}},2,{0,2,0},{},jobs),
            "keep the only M0 landing of a terminal group");
    // A different available landing in the geometry-only control.
    top.at(8).erase(28);
    add_site(top,{28,4,1,true});
    require(row_witness(top,1,4560).empty(),"rerouted net76 landing");
    CutRow saved;
    for (auto site:std::vector<CutSite>{{35,4,0,false},{37,4,1,false},{38,4,1,false},{40,4,2,false}})
        add_site(saved,site);
    auto lower=row_witness(saved,0,4560);
    require(!lower.empty(),"saved D/CIX/net76 cuts at x=1083/1168.5 on y=100");
    for (int t:{2,6}) for (auto site:std::vector<CutSite>{{35,t,0,false},{37,t,1,false},{38,t,1,false},{40,t,2,false}})
        add_site(saved,site);
    saved.erase(4);
    require(row_witness(saved,0,4560).empty(),"two physically mergeable long B pairs at 85.5 nm");
    CutRow bottom;
    for (auto site:std::vector<CutSite>{{26,4,0,false},{28,4,1,false},{29,8,2,false},{31,8,3,false}})
        add_site(bottom,site);
    require(!row_witness(bottom,0,4560).empty(),"A-mask 85.5 nm cuts rejected");
    bottom.at(8).erase(29);bottom.at(8).erase(31);
    add_site(bottom,{30,8,2,false});add_site(bottom,{32,8,3,false});
    require(row_witness(bottom,0,4560).empty(),"A-mask 114 nm cuts allowed");
}
void check_saved_offset_domains() {
    // Upper-row M0 ownership of the archived 20-net seed-9 route.
    std::vector<NetRoute> nets;
    auto add=[&](const char* name,std::initializer_list<std::array<int,3>> sites) {
        nets.push_back({name,{},{},{0,0,-1}});
        for (auto [track,col,via]:sites) {
            Point m0{0,track*18,1,col},end=m0;
            if (via) end.z=2;
            nets.back().edges.emplace_back(m0,end);
        }
    };
    add("A",{{6,51,0},{6,52,0},{6,53,0},{6,54,0},{6,55,0},{6,56,1},{6,57,0}});
    add("C",{
        {4,53,0},{4,54,0},{4,55,0},{4,56,0},{4,57,0},{4,58,0},{4,59,0},{4,60,0},
        {4,61,0},{4,62,0},{4,63,0},{4,64,0},{4,65,0},{4,66,0},{4,67,0},{4,68,0},
        {4,69,0},{4,70,0},{4,71,0},{4,72,0},{4,73,0},{4,74,0},{4,75,0},{4,76,1}});
    add("CIX",{{6,12,1},{6,13,0},{6,14,0},{6,15,0},{6,20,1},{6,21,0},{6,22,0},{6,23,0},{6,24,0},{6,25,0}});
    add("COX",{
        {2,68,0},{2,69,0},{2,70,0},{2,71,0},{2,72,1},{2,73,0},{2,74,0},{2,75,0},
        {2,76,0},{8,68,0},{8,69,0},{8,70,0},{8,71,0},{8,72,1},{8,73,0},{8,74,0},
        {8,75,0},{8,76,0}});
    add("D",{
        {4,8,1},{4,9,0},{4,10,0},{4,11,0},{4,12,0},{4,13,0},{4,19,0},{4,20,0},
        {4,21,0},{4,22,0},{4,23,0},{4,24,0},{4,25,0},{4,26,0},{4,27,0},{4,28,0},
        {4,29,0},{4,30,0},{4,31,0},{4,32,1}});
    add("S",{
        {2,2,0},{2,3,0},{2,4,1},{2,5,0},{2,6,0},{8,0,0},{8,1,0},{8,2,0},
        {8,3,0},{8,4,1},{8,5,0},{8,6,0},{8,7,0},{8,8,0}});
    add("VDD@1:23",{{6,33,0},{6,34,0},{6,35,0}});
    add("net014",{{6,44,1},{6,45,0},{6,46,0},{6,47,0}});
    add("net04",{{2,54,0},{2,55,0},{2,56,0},{2,57,0},{2,58,0},{2,59,0},{2,60,0},{2,61,0},{2,62,0}});
    add("net06",{{8,54,0},{8,55,0},{8,56,0},{8,57,0},{8,58,0},{8,59,0},{8,60,0},{8,61,0},{8,62,0}});
    add("net07",{
        {2,52,1},{2,64,1},{6,68,1},{6,69,0},{6,70,0},{6,71,0},{6,72,0},{6,73,0},
        {6,74,0},{6,75,0},{8,52,1},{8,64,1}});
    add("net43",{{2,18,0},{2,19,0},{2,20,0},{2,21,0},{2,22,0},{2,23,0},{2,24,0},{2,25,0},{2,26,0}});
    add("net44",{{8,18,0},{8,19,0},{8,20,0},{8,21,0},{8,22,0},{8,23,0},{8,24,0},{8,25,0},{8,26,0}});
    add("net76",{{2,16,1},{2,28,1},{8,16,1},{8,28,1}});
    add("net98",{{6,0,1},{6,1,0},{6,2,0},{6,3,0},{6,4,0},{6,5,0},{6,6,0},{6,7,0}});
    std::vector<const NetRoute*> owners;
    for (const auto& n:nets) owners.push_back(&n);
    auto plan=native_cuts(owners,4560);
    require(!plan.violations && plan.cuts.size()==20 && plan.via_offsets.size()==21,
            "saved upper row: 20 cuts and 21 VIA0 must admit one joint plan");
}
void check_joint_cut_reselection() {
    Tracks grid(24,2,2);
    Job flexible{"flex",{{{4,2,0},{4,4,0}},{{8,2,0},{8,4,0}}},false,{}};
    Job fixed{"fixed",{{{2,2,0}},{{10,2,0}}},false,{}};
    for (auto job:{&flexible,&fixed}) {
        make_spanning_tree(*job);
        for (auto& group:job->contacts) for (Node n:group) Tracks::mark(grid.devices,grid.index(n));
    }
    for (int c=0;c<=grid.last;++c) for (int t=0;t<=grid.top;++t)
        Tracks::mark(grid.blocked,grid.index({c,t,2}));
    Node hotspot{6,2,1};
    PairWindows windows;
    require(windows.observe(0,1,hotspot)==PairWindows::Action::Single && windows.observe(1,0,{7,2,1})==PairWindows::Action::Joint,
            "reversed request in the same physical window triggers a pair repair");
    require(windows.observe(1,0,{7,4,1})==PairWindows::Action::Single,"independent track starts its own history");
    require(windows.observe(0,1,hotspot)==PairWindows::Action::Hold,"a hot pair cannot evict unilaterally");
    CutHistory history(grid.node_count());
    history.learn(grid,{{0,hotspot},{1,hotspot}});
    require(history.prices[grid.index(hotspot)]>0 && history.hits[grid.index(hotspot)]==1,
            "one conflict charges a contested resource once");
    auto direct=route_job(grid,flexible,{0});
    require(direct && direct->terminals.size()==2,"two-corridor history control must route");
    for (auto [a,b]:direct->edges) for (Point p:{a,b}) if (p.z==1)
        history.contest(grid,0,{p.col,p.y/18,1});
    auto priced=grid;
    priced.cut_prices=&history.prices;priced.owner_prices=history.for_owner(0);
    auto changed=route_job(priced,flexible,{0});
    require(changed && changed->terminals.front().y!=direct->terminals.front().y,
            "history must change the selected landing with identical geometry and link order");
    auto blocked=flexible;
    for (auto& group:blocked.contacts) group.resize(1);
    unsigned intercepts=0,trials=0;std::mt19937_64 seeds(1);
    auto join=[&](const Job& first) {
        return joint_cut_routes(grid,CutRows(2),{&first,&fixed},{0,1},{nullptr,nullptr},
                                hotspot,history,intercepts,trials,seeds);
    };
    require(!join(blocked),"both trees forced onto one corridor cannot commit");
    auto solution=join(flexible);
    require(solution && (*solution)[0].connected && (*solution)[1].connected,"both replacement genes must connect");
    CutRows rows(2);
    for (size_t side=0;side<2;++side) {
        record_cut_route(rows,(*solution)[side],side);
        for (Point t:(*solution)[side].terminals)
            require(t.y/18==(side==0 ? 4:2),"pair must select the alternate landings");
    }
    require(row_witness(rows[0],0,n7::x(grid.last)+pitch).empty(),"rerouted tracks have legal cut domains");
}
void check_grid() {
    for (int rows:{2,3,4}) for (int cap:{2,3,4,5}) {
        Tracks grid(20,rows,cap);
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
        require(m2.left>=0 && m2.right<=2052 && m2.right-m2.left==368,"full M2 landing inside the cell");
        require(m2.mask==((t/2)%2 ? 255:256),"M2 mask track phase");
        require((m3.left+m3.right)%176==0 && m3.right-m3.left==48,"44 nm M3 axes and 24 nm width");
        require((m4.bottom+m4.top)%304==0 && m4.top-m4.bottom==76,"76 nm M4 axes and 38 nm width");
        require((m5.left+m5.right)%304==0 && m5.right-m5.left==76,"76 nm M5 axes and 38 nm width");
        for (int z:{4,6,8,10}) {
            auto cut=rect(z);
            for (int metal:{z-1,z+1}) {
                auto pad=rect(metal);
                require(pad.left<=cut.left && pad.right>=cut.right &&
                        pad.bottom<=cut.bottom && pad.top>=cut.top,"via enclosure on both physical axes");
            }
        }
    }
    Rectangle a{32,255,0,0,400,40},b{32,255,0,560,400,600};
    require(track_conflict(a,b),"M2 forbidden parallel spacing");
    b.mask=256;
    require(!track_conflict(a,b),"independent mask phase");
    Placement p{{},{},28};
    Tracks grid(last_column(p),2);
    const auto graph=sat_grid(grid,{{"signal",{{{4,2,0}}},true,{}}},p);
    Node start{4,2,5};
    for (Node end:{Node{12,4,5},Node{13,6,5}}) {
        const auto& halo=grid.halo(start,NetRelation::Different);
        require(std::find(halo.begin(),halo.end(),grid.index(end))!=halo.end(),"M2 corner in population halo");
        require(std::any_of(graph.conflicts.begin(),graph.conflicts.end(),[&](const auto& pair) {
            return pair[0]==int(grid.index(start)) && pair[1]==int(grid.index(end)) && pair[2];
        }),"M2 corner in SAT inter-net conflicts");
    }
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
    cfg.rows=2;cfg.negotiated_routing=false;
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
        Point a{0,t*18,1,item.second},b=a;b.z=t==2 ? 2 : 1;item.first->edges.emplace_back(a,b);
    }
    auto plan=native_cuts({&l,&r},2280);
    require(!plan.violations && plan.cuts.size()==2 && plan.cuts[0].center==plan.cuts[1].center,
            "two tracks share a 160 nm CM0");
    require(plan.via_shift(14,2)==-5 && plan.via_shift(16,2)==5,"outward 2.5 nm VIA0 offsets");
    int center=plan.cuts[0].center;
    require(center-(x(14)-5)==62 && (x(16)+5)-center==62,"31 nm cut to real via center");
    auto pad=footprint(4,2,3,2280,960);
    require(pad.bottom==20 && pad.top==220,"100 nm bottom M1 pad");
    require(contact_conflict(20,73) && !contact_conflict(20,74),"37 nm contact clearance boundary");
}
// Check the archive gate on actual rectangles (integer coordinates are 0.5 nm).
void check_native_boundaries() {
    auto legal = [](const RowGeometry& g) { return native_metal_edges_ok(g,2280,2); };
    for (int rows:{2,3,4}) for (int mask:{255,256}) {
        RowGeometry exact;
        exact.box(32,mask,0,240,2280,280);
        require(native_metal_edges_ok(exact,2280,rows),"M2 may reach both cell sides");
        for (bool left:{true,false}) {
            auto bad=exact;
            if (left) --bad.boxes[0].left; else ++bad.boxes[0].right;
            require(!native_metal_edges_ok(bad,2280,rows),"out-of-bounds M2");
        }
        for (int c:{0,36}) {
            auto pad=footprint(c,2,5,2280,rows*height);
            require((c==0 ? pad.left==0 : pad.right==2280) && pad.right-pad.left==368,"edge M2 pad");
        }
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
    RowGeometry short_pair;
    for (int bottom:{40,520}) {
        short_pair.box(31,256,77,bottom,151,bottom+240);
        short_pair.box(159,250,99,bottom+60,139,bottom+100);
        short_pair.box(51,250,94,bottom+140,134,bottom+180);
    }
    require(legal(short_pair),"120 nm M1, biased VIA0 and centered VIA1, 120 nm end gap");
    RowGeometry tiny; tiny.box(31,256,77,40,151,240);
    require(!legal(tiny),"37 by 100 nm fails M1.A.1");
    auto insufficient=short_pair;
    --insufficient.boxes[0].top;
    --insufficient.boxes[0].bottom;
    require(!legal(insufficient),"short M1 insufficient VIA1 enclosure");
    insufficient=short_pair;
    for (size_t i=3;i<6;++i) {--insufficient.boxes[i].top;--insufficient.boxes[i].bottom;}
    require(!legal(insufficient),"short M1 119.5 nm end gap");
    RowGeometry ends;
    stem(ends,114,0);
    stem(ends,114,680);
    require(legal(ends),"M1 may reach both cell edges on one column");
    stem(ends,2280-114,680);
    require(legal(ends),"M1 may reach the opposite edge on a reflected column");
    ends.text(202,"A",114,120,31);
    Cell pin_cell{"edge",{"A"},{}};
    std::string evidence;
    require(pin_windows(ends,pin_cell,2280,2,evidence),"two usable windows on a boundary M1 pin");
    // An internal signal with an already on-grid but oversized M1
    // still has room for shortening around a fixed VIA0.
    RowGeometry long_stem;
    long_stem.box(31,255,419,60,493,580);
    long_stem.box(159,250,436,260,476,300);
    auto trimmed=shape_pin_stems(long_stem,2280,2);
    const auto& stripe=trimmed.boxes.back();
    require(stripe.layer==31 && stripe.top-stripe.bottom==280 &&
            stripe.top>=360 && stripe.bottom<=200,"trim M1 around a fixed via");
    long_stem.text(202,"A",456,280,31);
    auto preserved=shape_pin_stems(long_stem,2280,2);
    require(preserved.boxes.back().top-preserved.boxes.back().bottom==520,
            "preserve useful access windows when minimizing M1");
    auto standard=shape_pin_stems(ends,2280,2);
    require(std::any_of(standard.boxes.begin(),standard.boxes.end(),[](Rectangle b) {
        return b.left==114-37 && b.bottom==0 && b.top==280;
    }),"keep a legal original edge pin stem");
    ends.box(6,0,recessed_od,64,recessed_od+2*pitch+16,140);
    auto shaped=shape_pin_stems(ends,2280,2);
    require(std::any_of(shaped.boxes.begin(),shaped.boxes.end(),[](Rectangle b) {
        return b.left==114-37 && b.bottom%80==60 && b.top%80==20 && b.bottom<=120 && 120<=b.top;
    }),"choose foundry M1 line-end phases while preserving the labelled landing");
    require(pin_windows(shaped,pin_cell,2280,2,evidence),"line-end phases preserve both access windows");
    --ends.boxes.front().bottom;
    require(!legal(ends),"M1 must stay inside the cell");
    auto internal=low;
    stem(internal,114,560);
    require(legal(internal),"120 nm internal M1 end gap");
    --internal.boxes.back().bottom; --internal.boxes.back().top;
    require(!legal(internal),"119.5 nm internal M1 end gap");
    RowGeometry across;
    for (int row:{0,1}) for (int center:{342,513}) {
        int a=row_coordinate(row,40),b=row_coordinate(row,360);
        across.box(180,110,center-24,a,center+24,b);
        across.box(180,166,center-24,a,center+24,b);
    }
    require(legal(across),"mirrored pairs of printed long B cuts");
    across.boxes.front().top-=160;
    require(!legal(across),"85.5 nm pitch lost its physical companion track");
    auto cuts = [](std::vector<int> tracks) {
        NetRoute a{"A",{},{},{0,0,-1}},b{"B",{},{},{0,0,-1}};
        // Three forced cuts at successive 85.5 nm pitches.
        for (int t:tracks) for (auto [col,net]:std::vector<std::pair<int,NetRoute*>>{{4,&a},{6,&b},{7,&b},{9,&a},{10,&a},{12,&b}}) {
            Point site{0,t*18,1,col};net->edges.emplace_back(site,site);
        }
        return native_cuts({&a,&b},2280);
    };
    require(!cuts({2,6}).violations,"paired long B cuts at 85.5 nm");
    auto extended=cuts({2});
    require(!extended.violations && extended.cuts.size()==6,"three realized long B cuts across free companion track");
    require(cuts({4,8}).violations,"85.5 nm forbidden for long A");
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
    auto corners=[&](int dx,int dy,R rel) {
        Rectangle b{159,250,40+dx,40+dy,80+dx,80+dy};
        Rectangle pad{31,256,b.left-17,b.bottom-60,b.right+17,b.top+60};
        return track_conflict(a,b,rel,&m1,&pad);
    };
    for (int dx:{64,69,74,79}) {
        require(!corners(dx,40,R::Different),"printed foundry diagonal");
        require(corners(dx,39,R::Different),"horizontal PRL strictly above -20 nm");
    }
    require(!corners(52,40,R::Different) && corners(51,40,R::Different),"vertical PRL at -26 nm");
    require(corners(52,38,R::Same),"same-net horizontal directional spacing");
    require(corners(52,36,R::Same),"square VIA0 base radial minimum");
    require(corners(64,40,R::Unknown),"unknown owner retains conservative halo");
    std::vector<Via0Interval> cluster{{793,793,120},{793,793,280},{917,917,120}};
    require(via0_pattern_conflict(cluster).empty(),"peelable three-via triangle");
    cluster.push_back({917,917,280});
    require(via0_pattern_conflict(cluster).size()==4,"crossed four-via T0 core");
    std::vector<Via0Interval> wheel{{109,119,200},{223,233,120},{223,233,200},
                                    {223,233,360},{337,347,280}};
    require(via0_pattern_conflict(wheel).empty(),"calibrated native odd wheel with free offsets");
    wheel.insert(wheel.end(),cluster.begin(),cluster.end());
    require(via0_pattern_conflict(wheel).size()==4,"one legal wheel cannot excuse a separate crossed core");
    for (auto [dx,dy,limit]:{std::tuple{112,0,3},std::tuple{0,112,4},std::tuple{0,120,9}}) {
        std::vector<Via0Interval> chain;
        for (int k=0;k<limit;++k) chain.push_back({k*dx,k*dx,k*dy});
        require(via0_pattern_conflict(chain).empty(),"group limit inclusive");
        chain.push_back({limit*dx,limit*dx,limit*dy});
        require(via0_pattern_conflict(chain).size()==chain.size(),"overfull PRL group");
    }
    CutRow row;
    for (int t:{2,6}) for (int c:{4,6}) add_site(row,{c,t,c,true});
    CutPlan rejected;
    require(!realize_cut_row(row,2280,&rejected,nullptr) && cut_conflict(row,2280).size()==4,
            "all four VIA0 owners/coordinates survive T0 attribution");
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
    Tracks grid(32,2,2);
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
            Tracks tracks(30,4,permitted);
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

void check_gate_preflight() {
    Job fixed{"fixed",{{{3,4,1}}},true,{}};
    Job split{"split",{{{3,6,1}}},true,{}};
    std::string evidence;
    require(gate_landing_failure({fixed,split},2,evidence)==0 && !evidence.empty(),
            "two different split gates forced onto one column and row");
    split.contacts[0].push_back({3,16,1});
    require(!gate_landing_failure({split,fixed},2,evidence),"continuous PO can land across the seam");
    Job third{"third",{{{3,4,1},{3,18,1}}},true,{}};
    require(gate_landing_failure({split,third,fixed},2,evidence)==1,"three gates cannot fit in two rows");
    third.contacts[0].push_back({4,6,1});
    require(!gate_landing_failure({fixed,split,third},2,evidence),"alternative MD site is not a mandatory MP");
    require(!gate_landing_failure({fixed,fixed},2,evidence),"repeated net counted twice");
}

void check_compulsory_preflight() {
    Tracks grid(32,2,2);
    const int width=x(grid.last)+pitch;
    auto anchored=[](int c,int track) {
        Job job{"net"+std::to_string(c),{{{c,track,0}}},true,{}};
        make_spanning_tree(job);
        return job;
    };
    std::vector<CutSite> witness;
    for (auto cols:{std::array<int,3>{8,10,12},std::array<int,3>{4,14,24}}) {
        std::vector<Job> jobs;
        for (int c:cols) jobs.push_back(anchored(c,4));
        auto failure=compulsory_cut_conflict(jobs,2,width,witness);
        auto nets=run_population(grid,jobs,1,true,nullptr,RouteEffort::Screen);
        bool connected=std::all_of(nets.begin(),nets.end(),[](const auto& n){return n.connected;});
        require(connected==(cols.front()==4) && connected==!failure,"compulsory preflight/full population disagreement");
        if (failure) require(*failure==0 && !witness.empty(),"missing physical cut witness");
    }
    auto jobs=std::vector<Job>{anchored(8,4),anchored(10,4),anchored(12,4)};
    for (auto& group:jobs[1].contacts) group.push_back({24,group.front().track,0});
    require(!compulsory_cut_conflict(jobs,2,width,witness),"optional site made a hard cut witness");
    auto feasible=run_population(grid,jobs,1,true);
    require(std::all_of(feasible.begin(),feasible.end(),[](const auto& n){return n.connected;}),
            "optional alternate landing failed to route");
    jobs={anchored(8,4),anchored(10,4)};
    require(compulsory_cut_conflict(jobs,2,x(10)+pitch,witness)==0 &&
            !compulsory_cut_conflict(jobs,2,x(10)+2*pitch,witness),
            "cut proof ignored exact printed width");
    // A third owner may enter the opposite track between equal pads.
    // The final router preserves the bracket once routing is fixed.
    CutRow row;
    for (CutSite site:std::vector<CutSite>{{0,2,0,false},{2,2,1,false},
                                           {0,6,2,false},{2,6,2,false}}) add_site(row,site);
    require(!realize_cut_row(row,width,nullptr,nullptr) &&
            realize_cut_row(row,width,nullptr,nullptr,false,true),"modifiable flank entered compulsory proof");
    jobs={anchored(8,16),anchored(10,16),anchored(12,16)};
    require(compulsory_cut_conflict(jobs,2,width,witness)==1,"wrong mirrored physical row");
    jobs.push_back(jobs[1]);
    require(!compulsory_cut_conflict(jobs,2,width,witness),"ambiguous ownership used in cut proof");
}

void check_negotiation() {
    Tracks grid(20,2,2);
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
int main() {check_spacing_bounds();check_gate_tap_rows();check_contact_reachability();check_fast_route_equivalence();check_transformed_donors();check_shifted_tree();check_gate_preflight();check_compulsory_preflight();check_floating_fill_gate();check_fill_end_contacts();check_in_row_bridge();check_single_row_stems();check_order_recovery();check_alternate_landing_owner();check_joint_release();check_channel_pressure();
check_forest_fitness();check_corridor_search();check_cancellation();check_interface_tree();check_population_pin_windows();check_dynamic_tree();check_parallel_tiers();check_population_contact_coloring();check_contact_reselection();check_window_port_access();check_md_bridge();check_window_repair();check_cpo_endpoints();check_cpo_alternative();check_boundary_cpo_screen();check_joint_cut_reselection();check_saved_offset_domains();check_incremental_cuts();check_pode_opening();check_dummy_pode();check_native_boundaries();check_native_contacts();check_grid();check_cut_spacing();check_upper_branches();check_feedback();check_negotiation();std::cout<<"PASS rows 2-4 layers M2-M5, mirror, mask halo, rip-up, model exclusion, negotiated routing\n";}
