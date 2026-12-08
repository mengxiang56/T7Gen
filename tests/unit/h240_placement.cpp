#include "placement/euler_block.hpp"
#include "placement/h240_blocks.hpp"
#include "placement/single_block.hpp"
#include "tech/tsmc7/block_contacts.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include <cstdlib>
#include <iostream>

using namespace stdgen;
namespace {
void require(bool ok,const char* message) {
    if (!ok) throw std::logic_error(message);
}
Config h240(int rows=2) {
    Config cfg{};
    cfg.rows=rows;
    cfg.nppn=1;
    cfg.cpp=57;
    cfg.technology="tsmc7-h240-p57-svt";
    return cfg;
}
void rail_loads() {
    const auto path=std::filesystem::path(__FILE__).parent_path()/"data/rail_diffusions.cdl";
    const auto cells=read_cdl(path,true);
    const auto& cell=cells.at(0);
    validate_n7(cell);
    require(cell.devices.size()==4 && !cell.filtered_devices,"missing active MOS");
    require(cells.at(1).filtered_devices==3,"dummy, body or opposite-rail diffusion admitted");
    require(read_cdl(path).at(0).filtered_devices==4,"changed legacy CDL filtering");
    Placement layout{{},{},4};
    for (const auto& f:cell.devices) {
        auto& band=f.pmos ? layout.p : layout.n;
        band.push_back({f,2*int(band.size()),false});
        require(n7::own_rail_diffusions(f) && !n7::local_short(f),"signal gate strapped to rail");
    }
    auto routes=route_h240(cell,layout,h240(1));
    n7::RowGeometry geometry;
    n7::draw(geometry,layout,routes);
    auto covers=[&](int layer,int mask,int x,int y) {
        return std::any_of(geometry.boxes.begin(),geometry.boxes.end(),[&](const auto& b) {
            return b.layer==layer && b.mask==mask && b.left<x && x<b.right && b.bottom<y && y<b.top;
        });
    };
    for (bool p:{false,true}) for (const auto& d:p ? layout.p : layout.n) {
        for (auto col:{d.x,d.x+2}) for (int mask:{270,274})
            require(covers(179,mask,n7::x(col),p ? 446 : 34),"missing source/drain rail tap");
        require(!covers(84,2,n7::x(d.x+1),p ? 390 : 84),"unwanted gate-to-rail MP strap");
    }
    std::set<int> contacted;
    for (const auto& r:routes) if (r.name=="A" && r.connected && r.pin.z>=0)
        for (const auto& pt:r.terminals) {
            const int x=n7::x(pt.col),y=n7::y(pt.y/18);
            require(covers(84,2,x,y) && (covers(179,270,x,y) || covers(179,250,x,y)),
                    "missing physical signal gate contact");
            contacted.insert(pt.col);
        }
    for (const auto& d:layout.n) require(contacted.count(d.x+1),"unrouted shared signal gate");
}
Fet fet(int i,std::string drain,std::string gate,std::string source,bool p=false) {
    return {"M"+std::to_string(i),drain,gate,source,p ? "VPP" : "VBB",p,2};
}
void partitions() {
    Cell c{"roles",{},{fet(0,"X","A","VSS"),fet(1,"VSS","A","X"),fet(2,"X","B","VDD",true),
                       fet(3,"Y","X","VSS"),fet(4,"Y","X","VDD",true)}};
    const auto groups=placement::components_for_h240(c);
    require(groups==placement::DeviceGroups{{0,1,2},{3,4}},"CMOS D/S stage grouping or D/S->gate cut lost");
    z3::context ctx;
    const auto cost=placement::crossing_terminals(c,{0,0,1,2,2},
                                                   {ctx.int_val(0),ctx.int_val(1),ctx.int_val(0)},2);
    require(cost.get_numeral_int()==1,"crossing cost did not anchor all G/D/S terminals by row");
    // A pure D/S net can become external solely because a large block was cut.
    Cell cut{"cut",{},{fet(0,"joint","A","VSS"),fet(1,"joint","B","VDD",true)}};
    for (const auto& f:cut.devices) {
        Placement part{{},{},2};
        (f.pmos ? part.p : part.n).push_back({f,0,false});
        require(n7::block_diffusions(Cell{"only",{}, {f}},part,h240()).empty(),"unexpected internal pad");
        const auto pads=n7::block_diffusions(cut,part,h240());
        require(pads.size()==1 && pads.front().net=="joint","lost external diffusion at block boundary");
    }

    Cell large{"branches",{},{}};
    for (int i=0;i<14;++i)
        large.devices.push_back(fet(i,"OUT","G"+std::to_string(i%7),i<7 ? "VSS" : "VDD",i>=7));
    require(placement::components_for_h240(large).size()==1,"split a comfortable 7N/7P block");
    for (int i=14;i<19;++i) large.devices.push_back(fet(i,"OUT","extra","VSS"));
    auto parts=placement::components_for_h240(large);
    require(parts.size()==2,"oversize branch not split");
    std::set<size_t> seen;
    for (const auto& part:parts) {
        size_t n=0,extra=0;
        for (auto i:part) {
            require(seen.insert(i).second,"overlapping blocks");
            n+=!large.devices[i].pmos;
            extra+=i>=14;
        }
        require(n<=8 && part.size()-n<=8 && (!extra || extra==5),"capacity or parallel bundle split");
    }
    require(seen.size()==large.devices.size(),"missing device after split");
}
void right_fill() {
    // Compare the row solver's necessary condition to the drawn OD budget.
    // Include a stagger of three or more sites, where the opposite active
    // gates can obstruct a filler and the modulo test must remain conditional.
    bool obstructed=false;
    for (int upper_end=2;upper_end<=16;upper_end+=2) {
        for (int boundary=upper_end;boundary<=upper_end+24;boundary+=2) {
            Placement p{{},{},boundary};
            for (int side:{0,1}) {
                auto& band=side ? p.p : p.n;
                const int end=side ? upper_end : 2;
                for (int col=0;col<end;col+=2)
                    band.push_back({fet(col,"Q","A","Q",side),col,false});
            }
            n7::RowGeometry geometry;
            n7::draw(geometry,p,{});
            std::string failure;
            const bool legal=n7::budget_od(geometry,p,failure);
            const bool reachable=n7::right_fill_reachable(2,upper_end,boundary) &&
                                 n7::right_fill_reachable(upper_end,2,boundary);
            require(!legal || reachable,"discarded a printable FILL3 chain");
            if (upper_end==2) require(legal==reachable,"unobstructed right OD pitch");
            const bool lower_closed=std::any_of(geometry.boxes.begin(),geometry.boxes.end(),[&](const auto& b) {
                return b.layer==6 && b.bottom==64 && b.right==n7::width(p)-49;
            });
            if (lower_closed && (boundary-2)%6!=0) {
                require(n7::right_fill_reachable(2,upper_end,boundary),"obstructed filler assumed periodic");
                obstructed=true;
            }
        }
    }
    require(obstructed,"missing obstructed FILL3 example");
}
void euler() {
    // Four odd vertices on the X star, a separate F-H component and three
    // identical fingers (including a reversed CDL D/S order).
    Cell part{"mixed",{},{fet(0,"X","A","VSS"),fet(1,"VSS","A","X"),fet(2,"X","A","VSS"),
        fet(3,"X","B","D"),fet(4,"X","C","E"),fet(5,"F","G","H"),
        fet(6,"U","A","VDD",true),fet(7,"U","B","VDD",true)}};
    Cell whole=part;
    whole.devices.push_back(fet(8,"U","F","VSS"));
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(15);
    PlacementFeedback budget{end,{}};
    const auto cfg=h240();
    auto candidates=placement::local_candidates(part,whole,cfg,&budget);
    require(candidates.size()>1 && candidates.size()<=4,"expected diverse Euler candidates");
    std::set<std::vector<std::string>> faces;
    int last_width=0;
    for (const auto& p:candidates) {
        require(p.width>=last_width,"unsorted candidates");
        last_width=p.width;
        std::vector<std::string> face{std::to_string(p.width)};
        std::set<std::string> names;
        std::vector<std::string> equivalent;
        for (auto band:{&p.n,&p.p}) {
            const auto columns=n7::stripe(*band);
            face.push_back(columns.count(0) ? columns.at(0) : "");
            face.push_back(columns.count(p.width) ? columns.at(p.width) : "");
            int last=-2;
            for (const auto& d:*band) {
                require(d.x>=last+2 && d.x%2==0 && d.x+2<=p.width,"invalid band coordinates");
                last=d.x;
                require(names.insert(d.fet.name).second,"duplicate device");
                if (!d.fet.pmos && d.fet.gate=="A") equivalent.push_back(d.fet.name);
            }
        }
        const auto n=n7::stripe(p.n),upper=n7::stripe(p.p);
        n7::RowGeometry geometry;
        n7::draw(geometry,p,{});
        for (const auto& [x,net]:upper) if (x%2 && n.count(x) && n.at(x)!=net)
            require(std::any_of(geometry.boxes.begin(),geometry.boxes.end(),[&](const auto& b) {
                return b.layer==17 && b.mask==11 && b.left<n7::x(x) && n7::x(x)<b.right &&
                       b.bottom<n7::height/2 && n7::height/2<b.top;
            }),"unlike gates share uncut PO");
        require(faces.insert(face).second,"duplicate width/end face");
        require(names.size()==part.devices.size() && p.n.size()==6 && p.p.size()==2,"missing device");
        require(equivalent==std::vector<std::string>{"M0","M1","M2"},"parallel symmetry broken incorrectly");
        require(n7::block_contacts_feasible(n7::block_diffusions(whole,p,cfg),end),"infeasible Euler result");
    }
    part.devices.resize(6);
    auto single=placement::euler_candidates(part,whole,cfg,end);
    require(!single.empty() && single.front().p.empty(),"missing unilateral Euler layout");
}

void contact_filter() {
    Cell cell{"contacts",{},{}};
    Placement tight{{},{},8};
    for (bool p:{false,true}) {
        const std::string rail=p ? "VDD" : "VSS",side=p ? "upper" : "lower";
        std::array<std::string,5> chain{rail,side,"joint",side,rail};
        for (int i=0;i<4;++i) {
            auto f=fet(int(cell.devices.size()),chain[i],i==0 || i==3 ? "A" : "B",chain[i+1],p);
            cell.devices.push_back(f);
            (p ? tight.p : tight.n).push_back({f,2*i,false});
        }
    }
    const auto cfg=h240();
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    require(!n7::block_contacts_feasible(n7::block_diffusions(cell,tight,cfg),end),
            "tight MD conflict fixture is feasible");
    auto candidates=placement::euler_candidates(cell,cell,cfg,end);
    require(!candidates.empty(),"failed to recover from tight MD conflict");
    for (const auto& p:candidates)
        require(n7::block_contacts_feasible(n7::block_diffusions(cell,p,cfg),end),"accepted infeasible MD layout");
}
}
int main() {
    setenv("STDGEN_SEED","1",1);
    rail_loads();
    partitions();
    right_fill();
    euler();
    contact_filter();
    std::cout<<"PASS rail loads, role-aware partitions, crossing terminals and contact-checked Euler candidates\n";
}
