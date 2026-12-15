#include "placement/paired_model.hpp"
#include "placement/layout_key.hpp"
#include "placement/tile_frontier.hpp"
#include "placement/row_compaction.hpp"
#include "placement/route_feedback.hpp"
#include "placement/routed_refinement.hpp"
#include "routing/detail.hpp"
#include "routing/single_row_contacts.hpp"
#include "tech/tsmc7/channel.hpp"
#include "placement/euler_block.hpp"
#include "placement/row_assignment.hpp"
#include "placement/row_trails.hpp"
#include "placement/paired_model.hpp"
#include "placement/trail_cones.hpp"
#include "placement/h240_blocks.hpp"
#include "placement/single_block.hpp"
#include "placement/sa_global.hpp"
#include "tech/tsmc7/native_contacts.hpp"
#include "tech/tsmc7/block_contacts.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/diffusion_seams.hpp"
#include <cstdlib>
#include <future>
#include <thread>
#include "placement/producer_schedule.hpp"
#include "placement/partition_tiles.hpp"
#include "placement/cone_tiles.hpp"
#include "placement/area_seeds.hpp"
#include <iostream>

using namespace stdgen;
namespace {
void require(bool ok,const char* message) {
    if (!ok) throw std::logic_error(message);
}
Config h240(int rows=2) {
    Config cfg{};
    cfg.rows=rows;
    return cfg;
}
void area_seeds() {
    Cell cell{"rows",{"z","in"},{}};
    for (int i=0;i<4;++i) for (bool p:{false,true})
        cell.devices.push_back({std::to_string(cell.devices.size()),"net"+std::to_string(i),
            i<2 ? "entryA":"entryB",p ? "VDD":"VSS",p ? "VPP":"VBB",p,2});
    placement::DeviceGroups groups{{0},{1},{2},{3},{4},{5},{6},{7}};
    PlacementFeedback budget{Config::Clock::now()+std::chrono::seconds(1),{}};
    auto seeds=placement::diffusion_assignments(cell,groups,budget);
    require(seeds.size()==7,"enumerate nonempty two-row partitions modulo reflection");
    require(seeds.front()==std::vector<int>({1,1,1,1,0,0,0,0}),"prefer near-equal diffusion costs and fewer cuts");
    for (const auto& seed:seeds) for (size_t i=0;i<groups.size();i+=2)
        require(seed[i]==seed[i+1],"split a non-rail diffusion across the seed rows");
    budget.cancelled=[]{return true;};
    require(placement::diffusion_assignments(cell,groups,budget).empty(),"area seed ignored cancellation");
}

void fusion_partition() {
    Cell cell{"anonymous",{"common"},{}};
    for (int i=0;i<8;++i) {
        auto& group=cell.instances.emplace_back();
        std::string local="local"+std::to_string(i);
        for (int j=0;j<8;++j) for (bool p:{false,true}) {
            group.push_back(cell.devices.size());
            cell.devices.push_back({"d"+std::to_string(cell.devices.size()),local,
                j ? "common":"link"+std::to_string(i/2),p ? "VDD":"VSS",p ? "VPP":"VBB",p,2});
        }
    }
    PlacementFeedback budget{Config::Clock::now()+std::chrono::seconds(2),{}};
    auto leaves=placement::fusion_tiles(cell,2,11,budget);
    require(leaves.size()==4,"expected two columns of two-row leaves");
    std::set<std::string> seen;
    for (const auto& part:leaves) {
        require(part.pins==std::vector<std::string>{"common"},"lost control or exposed local nets");
        for (const auto& d:part.devices)
            require(seen.insert(d.name).second,"duplicated a device across fusion partitions");
    }
    require(seen.size()==cell.devices.size(),"missing source devices");
    Cell uneven{"other",{"control"},{}};
    for (int pairs:{28,12,10}) {
        auto& instance=uneven.instances.emplace_back();
        for (int i=0;i<pairs;++i) {
            auto output="x"+std::to_string(uneven.devices.size());
            for (bool p:{false,true}) {
                instance.push_back(uneven.devices.size());
                uneven.devices.push_back({"t"+std::to_string(uneven.devices.size()),output,"control",
                                          p ? "VDD":"VSS",p ? "VPP":"VBB",p,2});
            }
        }
    }
    auto balanced=placement::fusion_tiles(uneven,3,17,budget);
    require(balanced.size()==3,"three bands for uneven source groups");
    seen.clear();
    for (const auto& leaf:balanced) {
        require(leaf.devices.size()<56,"oversized source instance never reopened");
        std::map<std::string,int> outputs;
        for (const auto& dev:leaf.devices) {
            ++outputs[dev.drain];
            require(seen.insert(dev.name).second,"duplicate redistributed device");
        }
        for (const auto& entry:outputs) require(entry.second==2,"broke source/drain connectivity group");
    }
    require(seen.size()==uneven.devices.size(),"incomplete redistribution");
    budget.cancelled=[] {return true;};
    require(placement::fusion_tiles(cell,2,11,budget).empty(),"fusion partition ignored cancellation");
}

void cone_reuse() {
    Cell cell{"anonymous",{"shared","a","b"},{}};
    for (std::string out:{"a","b"}) for (int i=0;i<6;++i) for (bool type:{false,true})
        cell.devices.push_back({"m"+std::to_string(cell.devices.size()),out,i%2 ? "shared":"g"+out,
                                type ? "VDD":"VSS",type ? "VPP":"VBB",type,2});
    PlacementFeedback budget{Config::Clock::now()+std::chrono::seconds(2),{}};
    auto tiles=placement::cone_tiles(cell,2,7,budget);
    require(tiles.size()==2 && tiles[0].pins.size()==2,"separate cones on single shared pin");
    Placement leaf{{{tiles[0].devices[0],0,false,0}},{},2};
    auto trees=std::make_shared<std::vector<NetRoute>>();
    trees->push_back({tiles[0].devices[0].drain,{},{},{0,0,-1},false});
    leaf.route_seeds=trees;
    auto copy=placement::clone_tile(tiles[0],leaf,tiles[1]);
    require(copy && copy->n[0].fet.name==tiles[1].devices[0].name &&
            copy->route_seeds->front().name==tiles[1].devices[0].drain &&
            trees->front().name==tiles[0].devices[0].drain,"renamed cone and independent donor tree");
    auto incompatible=tiles[1];
    incompatible.devices.back().gate="independent";
    require(!placement::clone_tile(tiles[0],leaf,incompatible),"reject split gate mapping");
    incompatible=tiles[1];
    ++incompatible.devices.back().fins;
    require(!placement::clone_tile(tiles[0],leaf,incompatible),"cannot reuse different fingers");
    budget.cancelled=[] {return true;};
    require(placement::cone_tiles(cell,2,7,budget).empty(),"cancelled cone ordering published a tile");
}

void tile_partition() {
    Placement banks{{},{},4};
    for (int row:{0,1}) for (int col:{0,2}) {
        Fet f{"finger","out","in","VSS","VBB",false,2};
        if (col) std::swap(f.source,f.drain);
        banks.n.push_back({f,col,false,row});
    }
    require(placement::distributed_parallel_banks(banks),"parallel fingers ignore diffusion direction");
    banks.n.back().fet.gate="other";
    require(!placement::distributed_parallel_banks(banks),"independent gate must stay movable");
    // Two independent chains with a shared input. No cell or device names
    // carry placement information. Only actual ports and cut nets may escape.
    Cell cell{"anonymous",{"entry","exitA","exitB"},{}};
    for (std::string tag:{"A","B"}) {
        std::string input="entry";
        for (int i=0;i<5;++i) {
            auto out=i==4 ? "exit"+tag:tag+std::to_string(i);
            for (bool p:{false,true})
                cell.devices.push_back({std::to_string(cell.devices.size()),out,input,
                    p ? "VDD":"VSS",p ? "VPP":"VBB",p,2});
            input=out;
        }
    }
    PlacementFeedback budget{Config::Clock::now()+std::chrono::seconds(5),{}};
    auto groups=placement::split_tile_cells(cell,2,1,budget);
    require(groups.size()==2,"missing independent row pairs");
    const auto bands=placement::split_tile_cells(cell,2,1,budget,true);
    require(bands.size()==2 && bands[0].devices.size()==10 && bands[1].devices.size()==10,
            "balanced hierarchical split lost a diffusion chain");
    std::set<std::string> devices;
    for (const auto& group:groups) {
        require(group.devices.size()==10,"chain split across row pairs");
        require(group.pins.size()==2 && std::count(group.pins.begin(),group.pins.end(),"entry"),
                "wrong boundary ports on a row pair");
        std::map<std::string,int> diffusion;
        for (const auto& d:group.devices) {
            require(devices.insert(d.name).second,"duplicated transistor");
            ++diffusion[d.drain];
        }
        for (const auto& entry:diffusion) require(entry.second==2,"split a diffusion component");
    }
    require(devices.size()==cell.devices.size(),"lost transistor");
    Placement parent{{},{},4};
    for (int r:{0,1}) {
        parent.n.push_back({cell.devices[2*r],2*r,false,r});
        parent.p.push_back({cell.devices[2*r+1],2*r,false,r});
    }
    NetRoute top{"top",{{56,252,0,2}},{},{0,0,-1}};
    NetRoute crossing{"both",{{56,252,0,2},{0,36,0,0}},{},{0,0,-1}};
    parent.route_seeds=std::make_shared<const std::vector<NetRoute>>(std::vector<NetRoute>{top,crossing});
    auto inset=placement::inset_tiles(parent,2,2,2,budget.deadline);
    require(inset.size()==1 && inset[0].width==2 && inset[0].n[1].x==0 &&
            inset[0].route_seeds->size()==1 && inset[0].route_seeds->front().terminals.front().col==0,
            "an inset must drop non-rigid trees and translate intact donors");
    require(parent.width==4 && parent.n[1].x==2 && parent.route_seeds->size()==2,
            "refinement damaged the original solution");
    require(placement::inset_tiles(parent,2,2,2,Config::Clock::now()).empty(),"refinement missed its deadline");
    placement::RouteConflict sealed{1,{{"open",0,2,2,1,true,{"other"}},{"open",0,2,4,1,true,{"other"}}}};
    auto better=sealed;
    for (auto& s:better.sites) s.sealed=false;
    require(placement::fewer_sealed_groups(sealed,better) && !placement::fewer_sealed_groups(better,sealed),
            "side step did not distinguish sealed groups");
    for (auto& s:better.sites) s.net="different";
    require(!placement::fewer_sealed_groups(sealed,better),"side step changed the missing network");
    budget.cancelled=[] {return true;};
    require(placement::split_tile_cells(cell,2,1,budget).empty(),"tile search ignored cancellation");
}
void rail_loads() {
    const auto path=std::filesystem::path(__FILE__).parent_path()/"data/rail_diffusions.cdl";
    const auto cells=read_cdl(path);
    const auto& cell=cells.at(0);
    validate_n7(cell);
    require(cell.devices.size()==4 && !cell.filtered_devices,"missing active MOS");
    require(cells.at(1).filtered_devices==3,"dummy, body or opposite-rail diffusion admitted");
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
void regroup_checks() {
    using namespace placement;
    Config cfg=h240();
    cfg.negotiated_routing=false;
    const auto end=Config::Clock::now()+std::chrono::seconds(5);
    // Row 0 has three paired gates, row 1 has one. Only a cross-row
    // move can fit two sites per row. Preserve the shared signal b.
    Placement parent{{},{},6};
    Cell cell{"rows",{"a","b","c","u","v","w","z"},{}};
    for (bool p:{false,true}) {
        const std::string rail=p ? "VDD":"VSS";
        auto add=[&](int r,int x,std::string d,std::string g,std::string source) {
            auto f=fet(int(cell.devices.size()),d,g,source,p);
            cell.devices.push_back(f);
            (p ? parent.p:parent.n).push_back({f,x,false,r});
        };
        add(0,0,"a","u",rail);
        add(0,2,rail,"v","b");
        add(0,4,"b","w",rail);
        add(1,0,"c","z",rail);
    }
    parent.route_seeds=std::make_shared<std::vector<NetRoute>>();
    auto original=layout_key(parent);
    require(compact_rows(parent,2,4,4,end).empty(),"row overflow must block fixed-row contraction");
    auto proposals=refinement_batch(cell,cfg,parent,4,4,end);
    require(!proposals.empty(),"supply seam not available for cross-row packing");
    for (const auto& p:proposals) {
        std::map<std::string,int> assigned;
        std::set<std::string> names;
        for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band) {
            require(names.insert(d.fet.name).second,"duplicated device in regroup");
            require(assigned.emplace(d.fet.gate,d.row).first->second==d.row,"paired gate split");
        }
        require(names.size()==cell.devices.size() && p.width==4 && p.route_seeds==parent.route_seeds,
                "changed device set, target width or donor");
        require(assigned.at("v")==assigned.at("w") && assigned.at("u")==assigned.at("z") &&
                assigned.at("u")!=assigned.at("v"),"signal diffusion split or row overloaded");
        bool rejected=false;
        auto input=n7::prepare_row_route(cell,p,cfg,rejected);
        require(input && !rejected && n7::routing_pressure(*input)>=0,"invalid destination contacts");
    }
    // Identical devices and port count, different overlap of two gate nets.
    // Adjacent paired gates have shorter compulsory spans than distant ones.
    auto pressure=[](const std::array<std::string,4>& gates) {
        Placement model{{},{},8};
        Cell cell{"span",{"a","b"},{}};
        for (int r=0;r<2;++r) for (bool p:{false,true}) for (int x=0;x<4;++x) {
            auto signal="q"+std::to_string(r)+"_"+std::to_string(x/2);
            std::string rail=p ? "VDD":"VSS";
            auto f=fet(int(cell.devices.size()),x%2 ? signal:rail,
                       r ? "k"+std::to_string(x):gates[x],x%2 ? rail:signal,p);
            cell.devices.push_back(f);
            (p ? model.p:model.n).push_back({f,2*x,false,r});
        }
        bool rejected=false;
        auto inputs=n7::prepare_row_route(cell,model,h240(),rejected);
        require(bool(inputs),"unavailable synthetic cut pressure input");
        return n7::routing_pressure(*inputs);
    };
    require(pressure({"a","a","b","b"})<pressure({"a","b","a","b"}),
            "overlapping compulsory spans not penalized");
    require(layout_key(parent)==original && !cfg.fixed_width_nm,"modified incumbent or caller config");
    cfg.fixed_width_nm=228;
    require(refinement_batch(cell,cfg,parent,4,4,end).empty(),"regrouped fixed placement");
}
void exchange_checks() {
    using namespace placement;
    const auto end=Config::Clock::now()+std::chrono::seconds(2);
    Placement parent{{},{},8};
    std::map<std::string,int> origin;
    for (int row=0;row<3;++row) for (int i=0;i<4-row;++i) {
        auto gate="i"+std::to_string(origin.size());
        origin.emplace(gate,row);
        for (bool p:{false,true}) {
            const std::string rail=p ? "VDD":"VSS";
            auto device=fet(int(parent.n.size()+parent.p.size()),rail,gate,rail,p);
            (p ? parent.p:parent.n).push_back({device,2*i,false,row});
        }
    }
    const auto initial=layout_key(parent);
    auto proposals=exchange_rows(parent,3,6,96,end);
    bool direct=false,cycle=false;
    for (auto& p:proposals) {
        std::map<std::string,std::pair<int,int>> gates;
        std::set<std::string> names;
        std::set<std::pair<int,int>> moves;
        for (auto* band:{&p.n,&p.p}) for (auto& d:*band) {
            require(names.insert(d.fet.name).second,"exchange copied a finger");
            auto site=std::make_pair(d.row,d.x);
            require(gates.emplace(d.fet.gate,site).first->second==site,"gate pair separated");
            if (origin.at(d.fet.gate)!=d.row) moves.emplace(origin.at(d.fet.gate),d.row);
        }
        require(names.size()==18 && p.width==6,"invalid exchange cover");
        direct|=moves.size()==1;
        cycle|=moves.size()>=2 && moves.count({0,1}) && moves.count({1,2});
    }
    require(direct && cycle,"missing one-way transfer or three-row chain");
    require(layout_key(parent)==initial && exchange_rows(parent,3,4,32,end).empty(),"invalid contraction");
    // Two disjoint chains have exchanged their middle edges. An
    // in-place swap only returns those edges at the wrong end. Jointly
    // choosing their positions and direction can remove all four gaps.
    Placement broken{{},{},14};
    Cell mixed{"mixed",{},{}};
    mixed.instances.resize(2);
    for (int r=0;r<2;++r) for (int i=0;i<3;++i) for (bool high:{false,true}) {
        int group=i==2 ? 1-r:r;
        int step=i==0 ? 0:i==1 ? 2:1;
        auto terminal=[&](int end){return "n"+std::to_string(group)+"_"+std::to_string(end);};
        auto f=fet(int(mixed.devices.size()),terminal(step),"k"+std::to_string(r*3+i),terminal(step+1),high);
        mixed.instances[group].push_back(mixed.devices.size());
        mixed.devices.push_back(f);
        (high ? broken.p:broken.n).push_back({f,6*i,false,r});
    }
    require(exchange_rows(broken,2,6,24,end).empty(),"contiguous substitution unexpectedly closed two chains");
    auto chains=rethread_rows(mixed,broken,2,6,24,end);
    require(!chains.empty(),"failed to reinsert two interior edges");
    for (const auto& chain:chains) for (const auto* side:{&chain.n,&chain.p}) {
        require(side->size()==6,"dropped a chain endpoint");
        for (size_t i=1;i<side->size();++i) {
            const auto& a=side->at(i-1);
            const auto& b=side->at(i);
            if (a.row==b.row)
                require((a.flipped ? a.fet.drain:a.fet.source)==(b.flipped ? b.fet.source:b.fet.drain),
                        "joint reconstruction left a broken diffusion");
        }
    }
    Cell cell{"transaction",{},{}};
    cell.instances.resize(3);
    for (const auto* side:{&parent.n,&parent.p}) for (const auto& d:*side) {
        cell.instances.at(d.row).push_back(cell.devices.size());
        cell.devices.push_back(d.fet);
    }
    auto rebuilt=rethread_rows(cell,parent,3,6,16,end);
    require(!rebuilt.empty(),"joint assignment lost all balanced covers");
    for (const auto& p:rebuilt) {
        std::set<std::string> names;
        std::map<std::string,std::pair<int,int>> owners;
        int moved=0;
        for (const auto* side:{&p.n,&p.p}) for (const auto& d:*side) {
            auto at=std::make_pair(d.row,d.x);
            require(owners.emplace(d.fet.gate,at).first->second==at,"split paired gate");
            require(names.insert(d.fet.name).second && d.x>=0 && d.x+2<=6,"invalid joint cover");
            moved+=d.row!=origin.at(d.fet.gate);
        }
        require(names.size()==18 && moved>0 && p.width==6,"incomplete transaction");
    }
    require(rethread_rows(cell,parent,3,4,16,end).empty() &&
            rethread_rows(cell,parent,3,6,16,Config::Clock::now()).empty() &&
            layout_key(parent)==initial,"overflow, deadline or parent mutation");
    require(exchange_rows(parent,3,6,32,Config::Clock::now()).empty(),"expired exchange");
    parent.fixed_cpo.push_back({0,0,0,0});
    require(exchange_rows(parent,3,6,32,end).empty() && rethread_rows(cell,parent,3,6,16,end).empty(),"fixed cuts moved");
}

void contraction_checks() {
    using namespace placement;
    using Clock=Config::Clock;
    const auto end=Clock::now()+std::chrono::seconds(2);
    Placement parent{{},{},10};
    // A-B, C-D, C-B cannot fit in three sites in this order, even
    // after independent S/D reversal. Relocate the C-B edge to join.
    for (int r:{0,1}) for (bool p:{false,true}) {
        auto& band=p ? parent.p:parent.n;
        int k=6*r+3*int(p);
        band.push_back({fet(k,"a","i","b",p),0,false,r});
        band.push_back({fet(k+1,"c","j","d",p),6,true,r});
        band.push_back({fet(k+2,"c","k","b",p),8,false,r});
    }
    auto original=layout_key(parent);
    auto half=parent;
    ++half.width;
    require(layout_key(half)!=original,"half-pitch contours merged before placement");
    half=parent;
    half.extra_routing_site=true;
    require(layout_key(half)!=original,"routing site missing from placement key");
    auto result=compact_rows(parent,2,6,4,end);
    require(!result.empty(),"a short segment relocation must recover a diffusion join");
    for (const auto& p:result) {
        std::set<std::string> ids;
        require(p.width==6 && p.packed_rows,"wrong contracted contour");
        for (auto* band:{&p.n,&p.p}) {
            require(band->size()==6,"lost fingers during compaction");
            for (size_t i=0;i<band->size();++i) {
                const auto& d=(*band)[i];
                require(d.row==int(i/3) && d.x==int(i%3)*2,"wrong row or column");
                require(ids.insert(d.fet.name).second,"duplicate device");
                if (i%3) {
                    const auto& a=band->at(i-1);
                    require((a.flipped ? a.fet.drain:a.fet.source)==(d.flipped ? d.fet.source:d.fet.drain),
                            "joined unlike diffusions");
                }
            }
        }
    }
    require(layout_key(parent)==original && compact_rows(parent,2,4,1,end).empty(),"invalid site capacity");
    require(!compact_rows(parent,2,10,4,end).empty() && compact_rows(parent,2,12,4,end).empty(),
            "must allow a peer but never an expansion");
    require(compact_rows(parent,2,6,1,Clock::now()).empty(),"expired refinement");
    std::reverse(parent.p.begin(),parent.p.end());
    require(layout_key(parent)==original,"enumeration affected the geometry key");
    parent.n.front().flipped=true;
    require(layout_key(parent)!=original,"different source/drain orientation merged");
    parent.fixed_cpo.push_back({0,0,1,1});
    require(compact_rows(parent,2,6,2,end).empty(),"fixed cuts must block refinement");
    require(RoutedCost{20,90,4}<RoutedCost{21,10,2} && RoutedCost{20,90,4}<RoutedCost{20,91,2} &&
            RoutedCost{20,90,4}<RoutedCost{20,90,5},"routed score must prefer area, span, via count");

    // The same producer can refine the incumbent. A failed one-site
    // reduction must not preclude the two-site alternative.
    PlacementFeedback feedback{end,{}};
    feedback.refinement_floor=4;
    std::vector<int> attempts;
    feedback.try_route_batch=[&](const std::vector<Placement>& batch) -> std::optional<Placement> {
        require(batch.size()==1,"mixed widths in contraction wave");
        const auto& p=batch.front();
        attempts.push_back(p.width);
        if (p.width==8 || p.width==4) return {};
        return p;
    };
    auto one=[&](const PlacementFeedback&,const Publish& send){send({Placement{{},{},10}});};
    auto edit=[](const Placement& prior,int w,size_t,Clock::time_point) {
        require(w<prior.width,"non-decreasing contraction");
        return std::vector<Placement>{Placement{{},{},w}};
    };
    auto best=service_producers(feedback,{one},edit);
    require(best && best->width==6 && attempts==std::vector<int>({10,8,6,4}),
            "failed contraction replaced the verified incumbent or skipped a gap");

    // The useful layout is behind a full queue of worse widths, then
    // more than six unsuccessful waves. The producer blocks at capacity one.
    auto late=[](const PlacementFeedback&,const Publish& send) {
        send({Placement{{},{},10}});
        for (int i=0;i<3;++i) send({Placement{{},{},12}});
        for (int i=0;i<8;++i) send({Placement{{},{},8}});
        send({Placement{{},{},6}});
    };
    attempts.clear();
    best=service_producers(feedback,{late});
    require(best && best->width==6 && attempts.size()==10 &&
            std::count(attempts.begin(),attempts.end(),8)==8,"late improvement hidden by stale waves");

    Placement shared{{},{},8};
    for (int row:{0,1,2}) shared.n.push_back({fet(row,"z","g","VSS"),0,false,row});
    auto counts=signal_counts(shared);
    require(counts.signals==2 && counts.crossings==2,"shared signals counted per row or rail");

    // The second layout at the floor competes only when the router
    // requests it. The callback returns the verified winner, never a trial.
    auto tied=[](const PlacementFeedback&,const Publish& send) {
        Placement first{{},{},4},second=first;
        second.plan_contacts=true;
        first.plan_contacts=false;
        send({first,second,Placement{{},{},6}});
    };
    feedback.compare_wiring=[] {return true;};
    feedback.try_route_batch=[&](const std::vector<Placement>& batch) -> std::optional<Placement> {
        attempts.push_back(batch.front().width);
        return batch.front();
    };
    attempts.clear();
    best=service_producers(feedback,{tied},edit);
    require(best && best->plan_contacts && attempts==std::vector<int>({4,4}),"lost peer or admitted wider candidate");
    auto seeded=[](const PlacementFeedback&,const Publish& send) {
        Placement p{{},{},8};
        p.route_seeds=std::make_shared<std::vector<NetRoute>>();
        send({p});
    };
    auto peer=[](const Placement& p,int w,size_t,Clock::time_point) {
        auto q=p;
        q.plan_contacts=true;
        if (w<p.width) q.width=w;
        return std::vector<Placement>{q};
    };
    attempts.clear();
    feedback.try_route_batch=[&](const std::vector<Placement>& batch) -> std::optional<Placement> {
        attempts.push_back(batch.front().width);
        if (batch.front().width<8) return {};
        return batch.front();
    };
    best=service_producers(feedback,{seeded},peer);
    require(best && best->plan_contacts && attempts==std::vector<int>({8,6,4,8}),
            "peer must follow both shrink attempts exactly once");
    feedback.try_route_batch=[&](const std::vector<Placement>& batch) -> std::optional<Placement> {
        attempts.push_back(batch.front().width);
        return batch.front();
    };
    feedback.compare_wiring=[] {return false;};
    attempts.clear();
    best=service_producers(feedback,{tied},edit);
    require(best && !best->plan_contacts && attempts.size()==1,"unnecessary wire refinement");
}

void diffusion_seams() {
    Placement prefix{};
    Placement low{{{fet(0,"A","gate","N"),0,false}},{},2};
    Placement high{{},{{fet(1,"VDD","gate","P",true),0,false}},2};
    n7::append_block(prefix,low,false);
    n7::append_block(prefix,high,false);
    require(prefix.width==4,"one-sided blocks acquired a collective diffusion break");
    // There is already one vacancy on N. One more is required even though
    // the immediately preceding block had no N device.
    n7::append_block(prefix,low,true);
    require(prefix.n.back().flipped && prefix.n.back().x==6,"recessed N face lost its PODE clearance");

    Placement two{{{fet(2,"A","g","N"),0,false},{fet(3,"B","h","N"),6,false}},
                  {{fet(4,"VDD","g","P",true),0,false},{fet(5,"P","h","VDD",true),6,false}},8};
    require(n7::compact_diffusion_seams(two,1,false).empty(),"merged mismatched N diffusion");
    two.n.back().flipped=true;
    auto options=n7::compact_diffusion_seams(two,1,false);
    require(options.size()==1 && options.front().width==4 && options.front().n.back().x==2 &&
            two.width==8 && two.n.back().x==6,"failed to retain both post-flip contours");
    for (int x:{0,2,4}) {
        two.n.push_back({fet(6+x,"VSS","G","VSS"),x,false,1});
        two.p.push_back({fet(7+x,"VDD","G","VDD",true),x,false,1});
    }
    auto multi=n7::compact_diffusion_seams(two,2,false);
    require(multi.size()==1 && multi[0].width==6 && multi[0].p.back().x==4 &&
            multi[0].compaction.row==0 && multi[0].compaction.removed==4,
            "compaction truncated the other row or lost its original coordinates");
    require(n7::compact_diffusion_seams(two,2,true).empty(),
            "fixed-width compaction ignored the right OD setback");
}
// An occupied contact on the left diffusion of an isolated device forces
// a local S/D flip. Keep the opposite band and the second terminal fixed.
void route_feedback_loop() {
    using namespace routing_detail;
    auto check=[](const std::string& open,const std::string& other) {
        Placement p{{{fet(0,open,"gate",other),2,false}},{{fet(1,"x","y","z",true),2,false}},6};
        auto route=[&](const Placement& layout,placement::RouteConflict& conflict) {
            const auto& d=layout.n.front();
            int col=d.x+(d.flipped?2:0);
            Job job{open,{{{col,4,0}},{{6,4,0}}},false,{}};
            make_spanning_tree(job);
            Tracks grid(8,2);
            Tracks::mark(grid.blocked,grid.index({2,4,0}));
            return run_population(std::move(grid),{job},1,true,nullptr,n7::RouteEffort::Explore,&conflict);
        };
        placement::RouteConflict conflict;
        auto failed=route(p,conflict);
        require(failed.size()==1 && !failed.front().connected && conflict.missing==1,"missing native witness");
        require(conflict.sites.size()==2 && conflict.sites[0].sealed && !conflict.sites[1].sealed &&
                conflict.sites[0].col==2 && conflict.sites[0].net==open,"incorrect contact witness");
        auto repairs=placement::repair_placements(p,conflict,1);
        require(repairs.size()==1 && repairs[0].width==p.width && !p.n[0].flipped &&
                repairs[0].p[0].x==2 && !repairs[0].p[0].flipped,"repair changed its parent or unaffected band");
        placement::RouteConflict clean;
        require(route(repairs[0],clean).front().connected && !clean.missing && clean.sites.empty() &&
                placement::repair_placements(repairs[0],clean,2).empty(),"repair did not close and stop");
        return std::make_pair(repairs[0].n[0].x,repairs[0].n[0].flipped);
    };
    require(check("alpha","omega")==check("zzz","aaa"),"repair depends on net spelling");
}
void contact_feedback_candidates() {
    Config cfg=h240();
    cfg.negotiated_routing=false;
    Placement p{{},{},12};
    Cell cell{"fixture",{"g"},{}};
    for (int r:{0,1}) for (bool high:{false,true}) for (int col=0;col<12;col+=2) {
        std::string rail=high ? "VDD" : "VSS";
        auto shared="junction"+std::to_string(col/4);
        auto d=fet(int(cell.devices.size()),col%4 ? shared : rail,"g",col%4 ? rail : shared,high);
        (high ? p.p:p.n).push_back({d,col,false,r});
        cell.devices.push_back(std::move(d));
    }
    PlacementFeedback feedback{std::chrono::steady_clock::time_point::max(),{}};
    placement::RouteConflict witness{1,{{"junction1",0,6,n7::global_track(1,4),1,true,{"g"}}}};
    auto candidates=feedback.repair_candidates(cell,cfg,p,witness,{},feedback.deadline);
    require(std::any_of(candidates.begin(),candidates.end(),[&](const auto& c){
        auto row=n7::row_view(c.placement,1);
        return c.placement.width==p.width && row.md_bridge==6 &&
               row.bridge_source_n==6 && row.bridge_source_p==6;
    }),"closed loop did not propose the implicated interior MD aperture");
    require(!p.plan_contacts && p.md_bridge<0,"repair mutated the incumbent");
    require(feedback.repair_candidates(cell,cfg,p,{}, {},feedback.deadline).empty(),"repaired a completed layout");
    cfg.fixed_devices="locked";
    require(feedback.repair_candidates(cell,cfg,p,witness,{},feedback.deadline).empty(),"moved a locked placement");
}
void partitions() {
    Cell c{"roles",{},{fet(0,"X","A","VSS"),fet(1,"VSS","A","X"),fet(2,"X","B","VDD",true),
                       fet(3,"Y","X","VSS"),fet(4,"Y","X","VDD",true)}};
    const auto groups=placement::components_for_h240(c);
    require(groups==placement::DeviceGroups{{0,1},{2},{3,4}},"different gates paired across a red net");
    c.devices[2].gate="A";
    require(placement::components_for_h240(c)==placement::DeviceGroups{{0,1,2},{3,4}},
            "lost parallel fingers or complementary red-net pairing");
    c.devices[2].gate="B";
    z3::context ctx;
    const auto cost=placement::crossing_terminals(c,{0,0,1,2,2},
                                                   {ctx.int_val(0),ctx.int_val(1),ctx.int_val(0)},2);
    require(cost.get_numeral_int()==1,"crossing cost did not anchor all G/D/S terminals by row");
    // A pure D/S net can become external solely because a large block was cut.
    Cell cut{"cut",{},{fet(0,"joint","A","VSS"),fet(1,"joint","B","VDD",true)}};
    for (const auto& f:cut.devices) {
        Placement part{{},{},2};
        (f.pmos ? part.p : part.n).push_back({f,0,false});
        require(n7::block_diffusions(Cell{"only",{}, {f}},part).empty(),"unexpected internal pad");
        const auto pads=n7::block_diffusions(cut,part);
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
void boundary_contours() {
    for (int gap:{-65,0,48,50,162,164,277})
        require(!n7::logic_od_edge(gap),"uncharacterized OD tip");
    require(n7::logic_od_edge(49) && n7::logic_od_edge(163),"two logic edge classes");
    n7::OdIntervals lower{{49,407},{505,977}},upper{{163,521},{847,1091}};
    require(n7::projected_od_flanks_ok(lower,upper),"49/163 nm projected OD flanks");
    require(n7::projected_od_flanks_ok(upper,lower),"mirrored projected OD flanks");
    ++upper.back().first;
    require(!n7::projected_od_flanks_ok(lower,upper),"long projected OD flank");
    --upper.back().first;
    --lower.front().second;
    require(!n7::projected_od_flanks_ok(lower,upper),"one projected OD flank must be at most 49 nm");
    lower.erase(lower.begin());
    require(!n7::projected_od_flanks_ok(lower,upper),"no dependence on OD from a neighbor");
    for (int col:{0,2}) {
        Placement p{{},{},4};
        p.n.push_back({fet(0,"N","G","Q"),col,false});
        p.p.push_back({fet(1,"P","G","Q",true),2-col,false});
        n7::RowGeometry g;
        n7::draw(g,p,{});
        std::string why;
        require(n7::budget_od(g,p,why),"mirrored complementary recessed bands");
        auto bad_height=g;
        auto od=std::find_if(bad_height.boxes.begin(),bad_height.boxes.end(),[](const auto& b){return b.layer==6;});
        --od->top;
        require(!n7::budget_od(bad_height,p,why),"incorrect physical OD band height");
        auto marker=std::find_if(g.boxes.begin(),g.boxes.end(),[](const auto& b){return b.layer==206;});
        marker->right-=1;
        require(!n7::budget_od(g,p,why),"partial PODE termination");
    }
    Placement p{{},{},8};
    for (bool high:{false,true})
        (high?p.p:p.n).push_back({fet(high,"N","G","Q",high),0,false});
    n7::RowGeometry g;
    n7::draw(g,p,{});
    std::string why;
    auto clear=g;
    require(n7::budget_od(clear,p,why),"FILL3 on uncontacted center PO");
    require(n7::unfilled_od_gaps(p)>0 && !n7::long_od_gaps(p),"raw unoccupied columns can take an isolated filler");
    int center=n7::x(7);
    for (int cy:{84,396}) {
        auto shorted=g;
        shorted.box(84,2,center-20,cy-20,center+20,cy+20);
        require(!n7::budget_od(shorted,p,why),"contacted FILL3 center");
    }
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

void red_net_stages() {
    using placement::DeviceGroups;
    // AO22 pull-down with two series arms and its dual pull-up. Loading
    // the output with an inverter turns it red without splitting the core.
    Cell ao{"ao",{},{
        fet(0,"X","A","L"),fet(1,"L","B","VSS"),fet(2,"X","C","R"),fet(3,"R","D","VSS"),
        fet(4,"VDD","A","J",true),fet(5,"VDD","B","J",true),
        fet(6,"J","C","X",true),fet(7,"J","D","X",true)}};
    DeviceGroups core{{0,1,2,3,4,5,6,7}};
    require(placement::components_for_h240(ao)==core,"AO22 core fractured");
    ao.devices.push_back(fet(8,"Y","X","VSS"));
    ao.devices.push_back(fet(9,"Y","X","VDD",true));
    core.push_back({8,9});
    require(placement::components_for_h240(ao)==core,"loaded AO22 core fractured");

    // Two tristate drivers share OUT. Each data input controls the
    // complementary rail edges. Their output-side clock gates cross.
    Cell latch{"latch",{},{
        fet(0,"OUT","E","N0"),fet(1,"N0","D","VSS"),
        fet(2,"OUT","EB","P0",true),fet(3,"P0","D","VDD",true),
        fet(4,"OUT","EB","N1"),fet(5,"N1","FB","VSS"),
        fet(6,"OUT","E","P1",true),fet(7,"P1","FB","VDD",true),
        fet(8,"FB","OUT","VSS"),fet(9,"FB","OUT","VDD",true),
        fet(10,"EB","E","VSS"),fet(11,"EB","E","VDD",true)}};
    const DeviceGroups branches{{0,1,2,3},{4,5,6,7},{8,9},{10,11}};
    require(placement::components_for_h240(latch)==branches,"cross-paired clocked latch drivers");
    auto external_clocks=latch;
    external_clocks.devices.resize(10);
    require(placement::components_for_h240(external_clocks)==DeviceGroups(branches.begin(),branches.end()-1),
            "clocked latch pairing depended on a local clock inverter");
    // The MUX version uses one common D/S node within each data branch.
    for (int i:{2,6}) {
        latch.devices[i].source=latch.devices[i-2].source;
        latch.devices[i+1].drain=latch.devices[i-1].drain;
    }
    require(placement::components_for_h240(latch)==branches,"cross-paired MUX transmission branches");
    // Exact netlists may strap these internal nodes with D==G==S dummy devices.
    // Self-shorted straps do not turn internal stack nodes into red nets, and
    // must keep each data arm intact without merging distinct arms.
    latch.devices.push_back(fet(12,"N0","N0","N0",true));
    latch.devices.push_back(fet(13,"N1","N1","N1"));
    const DeviceGroups strapped_branches{{0,1,2,3,12},{4,5,6,7,13},{8,9},{10,11}};
    require(placement::components_for_h240(latch)==strapped_branches,
            "strapped MUX shattered or merged distinct data arms");

    Cell tied{"straps",{},{
        fet(0,"X","X","X"),fet(1,"X","X","X"),fet(2,"X","X","X",true),
        fet(3,"Y","X","VSS"),fet(4,"Y","X","VDD",true)}};
    require(placement::components_for_h240(tied)==DeviceGroups{{0,1,2},{3,4}},
            "lost or incorrectly joined signal-strapped fingers");
}

void euler_supply_faces() {
    // Each band has a two-edge Euler circuit. Starting both on the
    // supply gives two complete rail faces at the minimum width.
    Cell ring{"ring",{},{
        fet(0,"X","A","VSS"),fet(1,"X","B","VSS"),
        fet(2,"Y","B","VDD",true),fet(3,"Y","A","VDD",true)}};
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    auto pool=placement::euler_candidates(ring,ring,end);
    require(!pool.empty() && pool.front().width==4,"Euler circuit lost its minimum width");
    const auto& best=pool.front();
    const auto n=n7::stripe(best.n),p=n7::stripe(best.p);
    for (int x:{0,best.width})
        require(n.at(x)=="VSS" && p.at(x)=="VDD","closed Euler circuit lost a supply face");
    for (int x:{1,3}) require(n.at(x)==p.at(x),"split gate outranked a shared gate at equal width");

    // A fully shared six-site sub-block supplies a compact order without
    // an additional optimization of the already tight width.
    Cell stage{"stage",{"G"},{}};
    for (int i=0;i<6;++i) for (bool high:{false,true})
        stage.devices.push_back(fet(2*i+high,"mid","G",high ? "VDD":"VSS",high));
    Cell chain=stage;
    chain.devices.push_back(fet(12,"Q","mid","VSS"));
    chain.devices.push_back(fet(13,"Q","mid","VDD",true));
    Placement compact{};
    PlacementFeedback budget{end,{}};
    auto choices=placement::local_candidates(stage,chain,h240(1),&budget,0,&compact);
    require(!choices.empty() && compact.width==12 && compact.n.size()==6 && compact.p.size()==6,
            "lost a minimum-width paired Euler order");
    for (int i=0;i<6;++i)
        require(compact.n[i].x==2*i && compact.p[i].x==2*i &&
                compact.n[i].fet.gate==compact.p[i].fet.gate,"broken gate pairs in compact order");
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
        require(n7::block_contacts_feasible(n7::block_diffusions(whole,p),end),"infeasible Euler result");
    }
    part.devices.resize(6);
    auto single=placement::euler_candidates(part,whole,end);
    require(!single.empty() && single.front().p.empty(),"missing unilateral Euler layout");
}

Cell test_cell(const placement::BlockAlternatives& choices) {
    Cell cell{"packing",{},{}};
    for (const auto& b:choices) for (auto band:{&b.front().n,&b.front().p})
        for (const auto& d:*band) cell.devices.push_back(d.fet);
    return cell;
}

using DeviceKey=std::tuple<std::string,int,int,bool>;
std::vector<DeviceKey> devices(const Placement& p) {
    std::vector<DeviceKey> key;
    for (auto band:{&p.n,&p.p}) for (const auto& d:*band)
        key.emplace_back(d.fet.name,d.x,d.row,d.flipped);
    return key;
}

void sa_packing() {
    auto cfg=h240();
    auto pair=[](int id,const std::string& left,const std::string& right) {
        Placement p{{},{},2};
        for (bool upper:{false,true})
            (upper ? p.p:p.n).push_back({fet(2*id+upper,left,"A",right,upper),0,false});
        return p;
    };
    auto a=pair(0,"X","Y"), b=pair(1,"Y","Z"), c=pair(2,"U","V");
    // Only b's second local orientation can share both N and P diffusions
    // with a. The isolated c forces a +4 gap; all three fit exactly.
    auto incompatible=b;
    incompatible.p.front().flipped=true;
    Placement other{{},{},10};
    for (bool upper:{false,true}) for (int i=0;i<5;++i)
        (upper ? other.p:other.n).push_back({fet(10+2*i+upper,"W","A","W",upper),2*i,false});
    placement::BlockAlternatives blocks{{a},{incompatible,b},{c},{other}};
    auto cell=test_cell(blocks);
    cfg.fixed_width_nm=7*57;
    PlacementFeedback feedback{std::chrono::steady_clock::time_point::max(),{}};
    auto run=[&](const std::set<placement::PackingKey>& seen) {
        return placement::sa_candidates(cell,blocks,{0,0,0,1},cfg,feedback,
                                        std::stoul(std::getenv("STDGEN_SEED")),4,seen);
    };
    auto pool=run({}), repeat=run({});
    require(!pool.empty() && pool.size()==repeat.size(),"unstable SA archive");
    std::set<placement::PackingKey> seen;
    for (size_t i=0;i<pool.size();++i) {
        const auto& p=pool[i].layout;
        require(pool[i].key==repeat[i].key && devices(p)==devices(repeat[i].layout),
                "seed did not reproduce SA order, sites and D/S");
        require(seen.insert(pool[i].key).second && p.width==10,"duplicate or incorrect fixed width");
        require(!pool[i].crossing,"merged PO terminals still demand a cross-row route");
        require(pool[i].od_islands==6,"incorrect printed OD island count");
        for (int r:{0,1}) {
            auto row=n7::row_view(p,r);
            n7::RowGeometry g;
            n7::draw(g,row,{}); // stripe checks actual shared source/drain names
            std::string reason;
            require(n7::budget_od(g,row,reason),"invalid printed SA diffusion");
            for (auto band:{&row.n,&row.p}) {
                int end=-1,joins=0,gaps=0;
                for (const auto& d:*band) {
                    require(d.x%2==0 && d.x>=0 && d.x>=end && d.x+2<=p.width,"illegal packed site");
                    joins+=d.x==end; gaps+=end>=0 && d.x==end+4; end=d.x+2;
                }
                if (!r) require(joins==1 && gaps==1,"incorrect exact block spacing");
            }
        }
    }
    for (const auto& c2:run(seen)) require(!seen.count(c2.key),"resubmitted mirror or previous packing");
    cfg.negotiated_routing=false;
    const unsigned seed=std::stoul(std::getenv("STDGEN_SEED"));
    const auto base=placement::sa_candidates(cell,blocks,{0,0,0,1},cfg,feedback,seed,2,{});
    const auto alternative=placement::sa_candidates(cell,blocks,{0,0,0,1},cfg,feedback,seed,1,
                                                     {base.at(0).key},true);
    require(!alternative.empty(),"distinct high-fanout packing available");
    std::set<placement::PackingKey> submitted;
    auto layouts=placement::sa_layouts(cell,blocks,{0,0,0,1},cfg,feedback,2,submitted);
    require(submitted.size()==2 && layouts.size()>=2 && devices(layouts[0])==devices(base.front().layout) &&
            devices(layouts[1])==devices(alternative.front().layout),"both annealing objectives reach routing");
    cfg.fixed_width_nm-=57;
    require(run({}).empty(),"overflowed fixed width");
}

void multirow_sa_dispatch() {
    auto cfg=h240(3);
    cfg.negotiated_routing=false;
    cfg.fixed_width_nm=4*57;
    // One two-gate chain per band. Repeated diffusion nets give the two
    // objectives distinct runner-up packings at the same fixed width.
    const std::array<std::string,6> chains{"DDB","ADB","DCD","DDD","CCB","ACA"};
    placement::BlockAlternatives blocks;
    const std::vector<int> rows{0,1,2};
    for (int r:rows) {
        Placement p{{},{},4};
        for (int high:{0,1}) for (int i:{0,1}) {
            const auto& chain=chains[2*r+high];
            auto f=fet(4*r+2*high+i,chain.substr(i,1),"G",chain.substr(i+1,1),high);
            (high ? p.p:p.n).push_back({f,2*i,false});
        }
        blocks.push_back({p});
    }
    const auto cell=test_cell(blocks);
    const auto deadline=std::chrono::steady_clock::time_point::max();
    const PlacementFeedback budget{deadline,{}};
    const auto base=placement::sa_candidates(cell,blocks,rows,cfg,budget,1,2,{});
    require(base.size()==2,"three-row baseline packings available");
    const auto fanout=placement::sa_candidates(cell,blocks,rows,cfg,budget,1,1,{base[0].key},true);
    require(fanout.size()==1 && fanout[0].fanout_cost<base[1].fanout_cost,
            "three-row fanout search finds a distinct lower-demand packing");

    for (bool sat:{false,true}) {
        cfg.sat_fallback=sat;
        PlacementFeedback feedback{deadline,{}};
        std::set<placement::PackingKey> submitted;
        auto batch=placement::sa_layouts(cell,blocks,rows,cfg,feedback,2,submitted);
        require(submitted==std::set<placement::PackingKey>{base[0].key,fanout[0].key} &&
                batch.size()>2 && devices(batch[0])==devices(base[0].layout) &&
                devices(batch[1])==devices(fanout[0].layout),"both objectives before electrical phases");
        for (const auto& p:batch)
            require(p.packed_rows && n7::width(p)==2*cfg.fixed_width_nm,"fixed width on every routing attempt");

        size_t attempts=0;
        feedback.try_route=[&](const Placement& p) {
            require(devices(p)==devices(batch.at(attempts)),"serial routing order within a width");
            return ++attempts==batch.size();
        };
        std::vector<std::vector<Placement>> cohort{batch};
        auto result=placement::route_width_cohort(cohort,feedback);
        require(result && devices(*result)==devices(batch.back()),"serial routing can accept a diffusion phase");
        submitted={base[0].key};
        auto remaining=placement::sa_layouts(cell,blocks,rows,cfg,feedback,2,submitted);
        require(remaining.size()>1 && submitted.size()==2,"singleton packing retains its phases");
        require(placement::sa_layouts(cell,blocks,rows,cfg,feedback,2,submitted).empty(),"order quota exhausted");
    }
    cfg.sat_fallback=false;
    cfg.negotiated_routing=true;
    std::set<placement::PackingKey> submitted;
    auto layouts=placement::sa_layouts(cell,blocks,rows,cfg,budget,2,submitted);
    require(layouts.size()==base.size(),"negotiated routing observes the order quota");
    for (size_t i=0;i<layouts.size();++i)
        require(devices(layouts[i])==devices(base[i].layout),"negotiated routing uses the baseline objective");
}

void width_cohorts() {
    auto layout=[](int cpp,int id) {
        Placement p{{},{},2*(cpp-2)};
        p.n.push_back({fet(id,"D","G","S"),0,false});
        return p;
    };
    const std::vector<std::vector<Placement>> input{
        {layout(17,0),layout(22,1),layout(17,2)},
        {layout(16,3),layout(18,4),layout(17,5)}};
    for (int success:{16,17,18,22}) {
        auto assignments=input;
        std::vector<int> visited;
        PlacementFeedback feedback{std::chrono::steady_clock::time_point::max(),{}};
        feedback.try_route_batch=[&](const auto& batch)->std::optional<Placement> {
            const int cpp=n7::width(batch.front())/n7::pitch;
            for (const auto& p:batch) require(n7::width(p)==cpp*n7::pitch,"mixed widths racing in worker pool");
            visited.push_back(cpp);
            if (cpp==success) return batch.front();
            return {};
        };
        auto winner=placement::route_width_cohort(assignments,feedback);
        std::vector<int> expected;
        for (int width:{16,17,18,22}) if (width<=success) expected.push_back(width);
        require(winner && visited==expected && assignments.empty(),"area priority and wider fallback across assignments");
    }
}

void asymmetric_row_edges() {
    Placement long_row{{},{},20},short_row{{},{},4};
    int id=0;
    for (bool high:{false,true}) {
        auto& band=high ? long_row.p : long_row.n;
        for (int x:high ? std::vector<int>{0,2,4,6,8,10,12,14} : std::vector<int>{0,2,4,6,8,10,16,18})
            band.push_back({fet(id++,"X","G","X",high),x,false});
        for (int x:{0,2})
            (high ? short_row.p : short_row.n).push_back({fet(id++,"Y","G","Y",high),x,false});
    }
    auto cfg=h240();
    placement::BlockAlternatives blocks{{long_row},{short_row}};
    auto cell=test_cell(blocks);
    PlacementFeedback budget{std::chrono::steady_clock::time_point::max(),{}};
    for (int width:{0,26,24,18}) {
        cfg.fixed_width_nm=width ? (width/2+2)*57 : 0;
        auto pool=placement::sa_candidates(cell,blocks,{0,1},cfg,budget,1,2,{});
        if (width==18) {require(pool.empty(),"row exceeds fixed footprint");continue;}
        require(!pool.empty(),"asymmetric rows require simultaneous edge translations");
        for (const auto& c:pool) {
            require(c.layout.width>=20 && (!width || c.layout.width==width),"actual padded width");
            for (int r:{0,1}) {
                auto row=n7::row_view(c.layout,r);
                n7::RowGeometry g;
                n7::draw(g,row,{});
                std::string reason;
                require(n7::budget_od(g,row,reason),"printed asymmetric OD witness");
            }
        }
    }
}

void sa_band_packing() {
    auto pack=[](const placement::BlockAlternatives& blocks,int columns) {
        auto cfg=h240(1);
        cfg.fixed_width_nm=(columns/2+2)*57;
        const auto cell=test_cell(blocks);
        PlacementFeedback feedback{std::chrono::steady_clock::time_point::max(),{}};
        auto pool=placement::sa_candidates(cell,blocks,std::vector<int>(blocks.size(),0),
                                           cfg,feedback,17,4,{});
        for (const auto& c:pool) {
            const auto& layout=c.layout;
            require(layout.width==columns && layout.n.size()+layout.p.size()==cell.devices.size(),
                    "wrong width or device count in band packing");
            for (auto band:{&layout.n,&layout.p}) {
                int end=0;
                for (const auto& d:*band) {
                    require(d.x>=end && d.x%2==0 && d.x+2<=columns,"unaligned or overlapping device");
                    end=d.x+2;
                }
            }
            n7::RowGeometry geometry;
            n7::draw(geometry,layout,{});
            std::string failure;
            require(n7::budget_od(geometry,layout,failure),"band packing failed printed OD budget");
        }
        return pool;
    };
    Placement n{{{fet(0,"X","A","VSS"),0,false}},{},2};
    Placement p{{},{{fet(1,"Y","A","VDD",true),0,false}},2};
    for (const auto& blocks:{placement::BlockAlternatives{{n},{p}},placement::BlockAlternatives{{p},{n}}}) {
        const auto pool=pack(blocks,2);
        require(!pool.empty(),"same-gate opposite-band singletons did not stack");
        for (const auto& c:pool)
            require(c.layout.n[0].x==0 && c.layout.p[0].x==0 && c.breaks==0 && c.od_islands==2,
                    "stacked singletons lost a column or added an OD break");
    }
    for (const char* gate:{"B","VDD"}) {
        p.p[0].fet.gate=gate;
        require(pack({{n},{p}},2).empty(),"unlike gates stacked across separate blocks");
    }

    // P spans both sites while the inset N device exposes VSS to the N singleton.
    Placement dual{{{fet(2,"VSS","B","Z"),2,false}},
                   {{fet(3,"VDD","A","P",true),0,false},{fet(4,"P","B","VDD",true),2,false}},4};
    const auto abutted=pack({{n},{dual}},4);
    require(!abutted.empty(),"empty P face prevented N rail sharing");
    for (const auto& c:abutted)
        require(c.breaks==0 && c.od_islands==2 && n7::stripe(c.layout.n).at(2)=="VSS",
                "N devices did not share their rail diffusion");

    // N shares a signal at the join. P already has two empty PODE sites
    // between its unlike diffusions inside the longer block's footprint.
    Placement long_n{{{fet(5,"L","A","J"),0,false},{fet(6,"J","A","K"),2,false},
                      {fet(7,"K","A","X"),4,false}},{{fet(8,"U","A","U",true),0,false}},6};
    Placement tail{{{fet(9,"X","A","R"),0,false}},{{fet(10,"V","A","V",true),0,false}},2};
    const auto staggered=pack({{long_n},{tail}},8);
    require(!staggered.empty(),"asymmetric dual-band faces wasted an existing PODE gap");
    for (const auto& c:staggered)
        require(c.breaks==1 && c.od_islands==3 && c.layout.p[1].x-c.layout.p[0].x==6,
                "asymmetric packing lost the P diffusion break");

    // The N singleton can share the left N diffusion, but its signal gate
    // must slide past the two interior P supply gates before it can land.
    Placement rails{{{fet(11,"VSS","A","VSS"),0,false}}, {},8};
    for (int i=0;i<4;++i)
        rails.p.push_back({fet(12+i,"VDD",i==0 ? "A" : i==3 ? "B" : "VDD","VDD",true),2*i,false});
    n.n[0].fet.gate="B";
    const auto shifted=pack({{rails},{n}},8);
    require(!shifted.empty(),"supply gate collision prevented a legal later origin");
    for (const auto& c:shifted) {
        const auto upper=n7::stripe(c.layout.p);
        for (const auto& d:c.layout.n)
            require(upper.at(d.x+1)==d.fet.gate,"signal gate landed on a P supply gate");
        require(c.breaks==1 && c.od_islands==3,"sliding off a diffusion join lost a PODE break");
    }

    // A malformed local alternative cannot enter the archive in either orientation.
    Placement bad=tail;
    bad.n.push_back(bad.n.front());
    require(pack({{bad}},2).empty(),"duplicate same-band gate column admitted");
    bad=dual;
    bad.n[0].x=1;
    require(pack({{bad}},4).empty(),"odd local device column admitted");
    bad=tail;
    bad.p[0].fet.gate="VDD";
    require(pack({{bad}},2).empty(),"local supply gate collision admitted");
}

void sa_seams() {
    auto cfg=h240(3);
    cfg.fixed_width_nm=6*57;
    placement::BlockAlternatives blocks;
    // On the first seam the two P gates agree at the ends while the N
    // gates disagree. On the second seam N owns the axis. The central
    // unilateral gates also exercise far-band fallback.
    const char* ng[][4]={{"X","F","G","X"},{"Y","F","G","Y"},{"Y","K","L","Y"}};
    const char* pg[][4]={{"P","","","P"},{"P","","","P"},{"Q","K","L","Q"}};
    for (int r=0;r<3;++r) {
        Placement p{{},{},8};
        for (int s:{0,1}) for (int i=0;i<4;++i) {
            auto gate=s ? pg[r][i]:ng[r][i];
            if (*gate) (s ? p.p:p.n).push_back({fet(r*8+s*4+i,"W",gate,"W",s),2*i,false});
        }
        blocks.push_back({p});
    }
    const auto cell=test_cell(blocks);
    PlacementFeedback feedback{std::chrono::steady_clock::time_point::max(),{}};
    const auto pool=placement::sa_candidates(cell,blocks,{0,1,2},cfg,feedback,17,4,{});
    require(!pool.empty(),"three-row SA produced no packings");
    for (const auto& c:pool) {
        const auto windows=n7::functional_windows(c.layout,3);
        int common=0;
        for (const auto& seam:windows.seams) common+=seam.size();
        int bridges=0;
        for (const auto& seam:windows.md) bridges+=seam.size();
        require(bridges>0 && bridges==c.md_bridges,"SA must reward the printed facing MD domains");
        require(common==c.common_gates && common>=4,"SA diverged from the printed seam owners");
        n7::RowGeometry g;
        for (int r=0;r<3;++r) {
            n7::RowGeometry local;
            n7::draw(local,n7::row_view(c.layout,r),{});
            n7::append_device_row(g,local,r,windows);
        }
        for (int r:{1,2}) for (int axis:windows[r]) {
            auto spans=n7::conducting_spans(g,17,axis);
            require(std::any_of(spans.begin(),spans.end(),[&](auto span){
                return span.first<r*n7::height && span.second>r*n7::height;
            }),"rewarded a cut PO axis");
        }
    }
}

void physical_branch_demand() {
    auto cfg=h240(2);
    cfg.fixed_width_nm=4*57;
    placement::BlockAlternatives blocks;
    for (int r:{0,1}) {
        Placement p{{},{},4};
        for (bool high:{false,true}) for (int i:{0,1})
            (high ? p.p:p.n).push_back({fet(4*r+2*high+i,"W","G","W",high),2*i,false});
        blocks.push_back({p});
    }
    PlacementFeedback feedback{std::chrono::steady_clock::time_point::max(),{}};
    for (bool fanout:{false,true}) {
        auto pool=placement::sa_candidates(test_cell(blocks),blocks,{0,1},cfg,feedback,17,2,{},fanout);
        require(!pool.empty(),"both placement objectives find the aligned chains");
        for (const auto& c:pool) {
            // Four bands of three shared W diffusions, minus three facing
            // bridges. G has two poly columns continuous through both rows.
            require(c.md_bridges==3 && c.common_gates==2 && c.branches==9 && c.fanout_cost==66,
                    "charged branches and fanout span must follow physical terminal groups");
        }
    }
}

void diffusion_phase_search() {
    Placement p{{},{},8};
    p.packed_rows=true;
    // Only the N island is reversible. Its two G gates can exchange sites
    // without changing the projected PO. The unlike P gates must stay put.
    p.n={{fet(0,"A","G","B",false),0,false},{fet(1,"B","G","C",false),2,false}};
    p.p={{fet(2,"D","X","E",true),0,false},{fet(3,"E","Y","F",true),2,false}};
    auto phases=placement::diffusion_phases(p,11,3);
    require(phases.size()==1 && devices(phases[0])!=devices(p),"one independent electrical reversal");
    const auto& q=phases[0];
    auto n=n7::stripe(p.n),reversed=n7::stripe(q.n);
    require(q.width==p.width && q.packed_rows && n7::stripe(q.p)==n7::stripe(p.p),"fixed gate sequence and width");
    for (int c=0;c<=4;++c) require(reversed.at(c)==n.at(4-c),"mirror retains the shared diffusion");
    require(q.n[0].fet.name==p.n[1].fet.name && q.n[1].fet.name==p.n[0].fet.name &&
            q.n[0].flipped && q.n[1].flipped,"reverse both terminal orientations");
    require(devices(placement::diffusion_phases(p,11,3).front())==devices(q),"deterministic island phases");
}

void sa_row_migration() {
    auto cfg=h240(2);
    cfg.fixed_width_nm=5*57; // exactly three contiguous devices per band
    placement::BlockAlternatives blocks;
    for (int i=0;i<6;++i) {
        Placement pair{{},{},2};
        for (bool p:{false,true}) {
            const std::string rail=p ? "VDD" : "VSS";
            (p ? pair.p : pair.n).push_back({fet(2*i+p,rail,"G"+std::to_string(i),rail,p),0,false});
        }
        blocks.push_back({pair});
    }
    auto cell=test_cell(blocks);
    PlacementFeedback feedback{std::chrono::steady_clock::time_point::max(),{}};
    auto pool=placement::sa_candidates(cell,blocks,{0,0,0,0,0,1},cfg,feedback,17,4,{});
    require(!pool.empty(),"failed to migrate from a 5:1 assignment into a 3:3 fixed width");
    for (const auto& candidate:pool) {
        std::set<std::string> seen;
        for (int r:{0,1}) {
            auto row=n7::row_view(candidate.layout,r);
            require(row.n.size()==3 && row.p.size()==3 && row.width==6,"unbalanced migrated rows");
            for (const auto* band:{&row.n,&row.p}) for (const auto& d:*band)
                require(seen.insert(d.fet.name).second,"migration duplicated a transistor");
            n7::RowGeometry g;
            n7::draw(g,row,{});
            std::string reason;
            require(n7::budget_od(g,row,reason),"migrated row failed printed OD budget");
        }
    }
}

void repeated_series_trails() {
    Cell cell{"renamed",{"u","v","w","q"},{}};
    for (int i=0;i<4;++i) {
        auto a="a"+std::to_string(i),b="b"+std::to_string(i);
        cell.devices.push_back(fet(6*i,"q","u",a));
        cell.devices.push_back(fet(6*i+1,b,"v",a));
        cell.devices.push_back(fet(6*i+2,b,"w","VSS"));
        for (int j=0;j<3;++j) cell.devices.push_back(fet(6*i+3+j,"VDD",cell.pins[j],"q",true));
        if (i%2) for (size_t k=cell.devices.size()-6;k<cell.devices.size();++k)
            std::swap(cell.devices[k].source,cell.devices[k].drain);
    }
    std::reverse(cell.devices.begin(),cell.devices.end());
    auto cfg=h240(2);
    PlacementFeedback budget{Config::Clock::time_point::max(),{}};
    auto orders=placement::stack_trail_candidates(cell,cfg,budget);
    require(!orders.empty(),"lost equivalent series chains with reversed terminals");
    for (const auto& p:orders) {
        require(p.width==12 && p.packed_rows,"incorrect compact stack extent");
        std::set<std::string> seen;
        for (int r=0;r<2;++r) {
            auto row=n7::row_view(p,r);
            auto n=n7::stripe(row.n),upper=n7::stripe(row.p);
            require(n.size()==13 && upper.size()==13,"stack diffusion discontinuity");
            for (int x=1;x<12;x+=2) require(n.at(x)==upper.at(x),"stack gate mismatch");
            for (auto side:{&row.n,&row.p}) for (const auto& d:*side)
                require(seen.insert(d.fet.name).second,"reused a physical series device");
        }
        require(seen.size()==cell.devices.size(),"omitted a series device");
    }
    cfg.fixed_width_nm=7*57;
    require(placement::stack_trail_candidates(cell,cfg,budget).empty(),"stack escaped fixed width");
    cfg.fixed_width_nm=0;
    cell.pins.push_back("a0");
    require(placement::stack_trail_candidates(cell,cfg,budget).empty(),"absorbed a tapped external diffusion");
    cell.pins.pop_back();
    budget.cancelled=[] {return true;};
    require(placement::stack_trail_candidates(cell,cfg,budget).empty(),"uncancellable stack walk");
}

void paired_diffusion_walks() {
    Cell cell{"paired",{"A","B","Z"},{}};
    for (bool high:{false,true}) {
        auto rail=high ? "VDD":"VSS";
        for (int i=0;i<5;++i) {
            auto device=fet(int(cell.devices.size()),i<3 ? "x":"Z",i<3 ? "A":"B",rail,high);
            if ((i%2)==high) std::swap(device.drain,device.source);
            cell.devices.push_back(std::move(device));
        }
    }
    auto cfg=h240(2);
    PlacementFeedback budget{Config::Clock::time_point::max(),{}};
    auto pool=placement::paired_trail_candidates(cell,cfg,budget,7);
    require(!pool.empty(),"missing odd paired cover");
    for (const auto& p:pool) {
        require(p.width==6 && p.packed_rows && p.from_row_trails,"paired walk missed capacity bound");
        std::set<std::string> devices;
        for (int r:{0,1}) {
            auto row=n7::row_view(p,r);
            auto n=n7::stripe(row.n),upper=n7::stripe(row.p);
            require(n.size()==upper.size() && n.size()==2*row.n.size()+1,"unpaired site or diffusion break");
            for (size_t x=1;x<n.size();x+=2)
                require(n.at(x)==upper.at(x),"separated matching gates");
            for (auto side:{&row.n,&row.p}) for (const auto& d:*side)
                require(devices.insert(d.fet.name).second,"duplicated physical finger");
        }
        require(devices.size()==cell.devices.size(),"dropped physical finger");
    }
    cfg.fixed_width_nm=5*57;
    require(placement::paired_trail_candidates(cell,cfg,budget,7).empty(),"ignored fixed width");
    cfg.fixed_width_nm=0;
    budget.cancelled=[] {return true;};
    require(placement::paired_trail_candidates(cell,cfg,budget,7).empty(),"ignored cancellation");
}

void paired_leaf_walks() {
    using namespace placement::paired;
    Cell cell{"leaf",{},{}};
    // Each half contains a series-parallel dual. No common continuous
    // gate order starts at the rail pair, but a signal start can visit
    // all four sites without a break.
    for (int i:{0,1}) {
        auto name=[i](const char* prefix){return prefix+std::to_string(i);};
        auto put=[&](std::string a,const char* gate,std::string b,bool high) {
            cell.devices.push_back(fet(int(cell.devices.size()),a,name(gate),b,high));
        };
        put(name("x"),"a","VSS",false);
        put(name("z"),"b",name("x"),false);
        put(name("z"),"c",name("y"),false);
        put(name("y"),"d","VSS",false);
        put(name("z"),"a",name("u"),true);
        put(name("z"),"b",name("u"),true);
        put(name("u"),"c","VDD",true);
        put(name("u"),"d","VDD",true);
    }
    Dual graph(cell);
    auto groups=components(graph);
    PlacementFeedback budget{Config::Clock::time_point::max(),{}};
    auto bank=segment_bank(graph,groups,2,false,32,3,budget,true);
    require(!bank.empty() && bank.begin()->first==4,"lost the signal-start leaf cover");
    for (const auto& entry:bank.begin()->second) {
        std::set<const Fet*> seen;
        for (const auto& row:entry.second) for (const auto& column:row) {
            require(column.devices[0].gate==column.devices[1].gate,"changed paired gate");
            for (const auto& edge:column.devices) seen.insert(edge.fet);
        }
        require(seen.size()==cell.devices.size(),"lost a leaf transistor");
        require(!measure(graph,entry.second,8).breaks,"split a continuous leaf path");
    }

    // The two functions are initially unrelated. Sharing a driven net
    // makes them candidates for a joint walk even after device shuffle.
    std::map<std::string,size_t> owner;
    for (size_t i=0;i<cell.devices.size();++i) owner[cell.devices[i].name]=i/8;
    require(segment_bank(graph,groups,2,false,32,3,budget,true,&owner).empty(),
            "mixed unrelated functions");
    for (auto& d:cell.devices) if (d.gate=="a1") d.gate="z0";
    std::reverse(cell.devices.begin(),cell.devices.end());
    Dual linked(cell);
    auto together=segment_bank(linked,components(linked),2,false,32,3,budget,true,&owner);
    require(!together.empty(),"lost connected functions during mixing");
    for (auto& entry:together.begin()->second) {
        std::set<std::string> seen;
        for (auto& row:entry.second) for (auto& c:row) {
            require(c.devices[0].gate==c.devices[1].gate,"separated equal gates in joint walk");
            for (auto& edge:c.devices)
                require(seen.insert(edge.fet->name).second,"duplicated a gate after mixing");
        }
        require(seen.size()==cell.devices.size(),"lost a gate after mixing");
    }
}

void paired_rail_stops() {
    Cell cell{"rail_stops",{"A","B"},{}};
    for (int i=0;i<6;++i) cell.pins.push_back("z"+std::to_string(i));
    for (bool high:{false,true}) {
        auto rail=high ? "VDD":"VSS";
        for (int i=0;i<6;++i)
            cell.devices.push_back(fet(int(cell.devices.size()),cell.pins[i+2],i%2 ? "A":"B",rail,high));
        for (int i=0;i<2;++i)
            cell.devices.push_back(fet(int(cell.devices.size()),rail,rail,rail,high));
    }
    auto cfg=h240(2);
    PlacementFeedback budget{Config::Clock::time_point::max(),{}};
    auto pool=placement::paired_trail_candidates(cell,cfg,budget,3);
    require(!pool.empty(),"missing segmented paired walk");
    for (const auto& p:pool) {
        require(p.width>=10 && p.route_seeds && !p.route_seeds->empty(),"missing breaks or probe forest");
        std::set<std::string> names;
        for (int r:{0,1}) {
            auto row=n7::row_view(p,r);
            auto n=n7::stripe(row.n),upper=n7::stripe(row.p);
            require(!n.empty() && n.size()==upper.size(),"unbalanced paired segment");
            for (const auto& [x,gate]:n) if (x%2)
                require(gate==upper.at(x) || (gate=="VSS" && upper.at(x)=="VDD"),"mispaired rail gate");
            for (auto side:{&row.n,&row.p}) for (const auto& d:*side)
                require(names.insert(d.fet.name).second,"repeated paired segment");
        }
        require(names.size()==cell.devices.size(),"dropped segment in rotation");
    }
}

void check_column_seam() {
    using namespace placement::tiles;
    Placement p{{},{},8};
    for (bool high:{false,true}) {
        auto& band=high ? p.p:p.n;
        band.push_back({{"left","a","g","junction","bulk",high,2},0,false,0});
        band.push_back({{"right","b","h","junction","bulk",high,2},2,true,0});
    }
    require(shared_seam(p,2),"both terminals share the junction");
    Placement a0{{p.n.front()},{p.p.front()},10},b0{{p.n.back()},{p.p.back()},10};
    require(contour_seam(a0,b0,2,false),"row-local aligned terminals");
    a0.n.push_back(a0.n.front());
    a0.n.back().row=1;
    a0.n.back().x=4;
    require(contour_seam(a0,b0,2,false) && !contour_seam(a0,b0,2,true),"overlapping contours after vertical flip");
    b0.p.front().flipped=false;
    require(!contour_seam(a0,b0,2,false),"contour checks both polarities");
    p.p.back().flipped=false;
    require(!shared_seam(p,2),"single polarity match at shared diffusion");
    p.p.back().x=4;
    require(!shared_seam(p,2),"one empty gate is not a full break");
    p.p.back().x=6;
    require(shared_seam(p,2),"standalone break with independent polarity");
    const Point a{0,4*18,3,0},b{0,5*18,3,0};
    NetRoute tree{"port",{a},{{a,b}},b,true,{{a,b}}};
    std::vector<NetRoute> donors;
    append_donors(donors,{tree},8,6,true,2,true);
    const auto& reflected=donors.front();
    require(reflected.pin.y==41*18 && reflected.pin.col==14 &&
            reflected.paths.front().front().y==42*18 &&
            reflected.terminals.front().col==14 && reflected.edges.front().second.y==41*18,
            "full stack reflection must move all route coordinates");
    require(tree.pin.y==5*18 && tree.pin.col==0,"source coordinates must not move");
}

void check_column_permutation() {
    using namespace placement::tiles;
    Cell whole{"columns",{"u","v","z","q"},{}};
    std::vector<Cell> columns{
        {"a",{"u","x"},{fet(0,"x","u","VSS")}},
        {"b",{"x","z"},{fet(1,"z","x","VDD",true)}},
        {"d",{"y","q"},{fet(2,"q","y","VDD",true)}},
        {"c",{"v","y"},{fet(3,"y","v","VSS")}}};
    for (const auto& c:columns)
        whole.devices.insert(whole.devices.end(),c.devices.begin(),c.devices.end());
    PlacementFeedback budget{Config::Clock::time_point::max(),{}};
    std::vector<size_t> order;
    auto invalid=columns;
    invalid[2].devices.front().gate="v";
    require(!align_pair(whole,invalid,order,budget) && invalid[2].name=="d",
            "a different internal net cannot inherit a column");
    auto mismatch=whole;
    mismatch.pins.back()="y";
    invalid=columns;
    require(!align_pair(mismatch,invalid,order,budget),"column external pins must correspond");
    require(align_pair(whole,columns,order,budget) && order==std::vector<size_t>({1,0}) &&
            columns[2].name=="c" && columns[3].name=="d","column permutation lost device order");
}

void paired_rail_balance() {
    using namespace placement::paired;
    Cell cell{"asymmetric",{"A","B","Z"},{
        fet(0,"Z","A","VSS"),fet(1,"Z","B","VSS"),
        fet(2,"Z","A","VDD",true),fet(3,"VDD","B","VDD",true)}};
    auto groups=components(Dual(cell));
    require(groups.size()==1 && groups[0][0].size()==2 && groups[0][1].size()==2,
            "unpaired complementary rail loop or empty residual component");
    require(groups[0][1].back().fet==&cell.devices[3],"lost identity of rail loop");
    cell.devices[3].gate="A";
    require(components(Dual(cell)).empty(),"consumed a loop of the wrong signal");
    cell.devices[1]=fet(1,"Z","Z","Z");
    cell.devices[3].gate="VDD";
    groups=components(Dual(cell));
    require(groups.size()==1 && groups[0][1].size()==2,
            "local strap did not admit a complementary short");

    // Six one-ended groups form three diffusion paths. The extra
    // pull-down edge needs the supply loop in its facing group.
    cell.devices[1]=fet(1,"Z","B","VSS");
    cell.devices[3].gate="B";
    for (int i=0;i<5;++i) {
        auto output="o"+std::to_string(i);
        cell.pins.push_back(output);
        for (bool high:{false,true})
            cell.devices.push_back(fet(int(cell.devices.size()),output,"A",high ? "VDD":"VSS",high));
    }
    PlacementFeedback budget{Config::Clock::time_point::max(),{}};
    auto candidates=placement::paired_trail_candidates(cell,h240(2),budget,7);
    require(!candidates.empty(),"missing oriented mixed component path");
    for (const auto& p:candidates) {
        std::set<std::string> names;
        for (int r:{0,1}) {
            auto row=n7::row_view(p,r);
            auto n=n7::stripe(row.n),upper=n7::stripe(row.p);
            for (auto [x,gate]:n) if (x%2)
                require(gate==upper.at(x),"misaligned gate on reoriented segment");
            for (auto side:{&row.n,&row.p}) for (const auto& d:*side)
                require(names.insert(d.fet.name).second,"duplicated transistor after reorientation");
        }
        require(names.size()==cell.devices.size(),"lost transistor after reorientation");
    }
}

void paired_multirow() {
    Cell cell{"segmented",{"a","b","c"},{}};
    for (bool high:{false,true}) {
        auto rail=high ? "VDD":"VSS";
        for (int i=0;i<3;++i) {
            auto out="Z"+std::to_string(i);
            if (!high) cell.pins.push_back(out);
            for (int j=0;j<=i;++j)
                cell.devices.push_back(fet(int(cell.devices.size()),out,cell.pins[i],rail,high));
        }
        for (int i=0;i<2;++i)
            cell.devices.push_back(fet(int(cell.devices.size()),rail,rail,rail,high));
    }
    auto cfg=h240(3);
    PlacementFeedback budget{Config::Clock::time_point::max(),{}};
    auto pool=placement::paired_trail_candidates(cell,cfg,budget,17);
    require(!pool.empty(),"missing multirow rail-stopped cover");
    for (const auto& p:pool) {
        require(p.width>=6 && p.route_seeds && !p.route_seeds->empty(),"unprobed multirow cover");
        std::set<std::string> seen;
        for (int r=0;r<cfg.rows;++r) {
            auto row=n7::row_view(p,r);
            auto n=n7::stripe(row.n),upper=n7::stripe(row.p);
            require(!n.empty() && n.size()==upper.size(),"unbalanced split");
            for (auto side:{&row.n,&row.p}) for (const auto& d:*side)
                require(seen.insert(d.fet.name).second,"repeated finger after path split");
        }
        require(seen.size()==cell.devices.size(),"lost transistor after path split");
    }
}

void mutable_trails() {
    Cell cell{"trails",{"in","out"},{}};
    for (int i=0;i<9;++i) for (bool high:{false,true}) {
        bool first=i<6;
        cell.devices.push_back(fet(2*i+high,first ? "node":"out",first ? "in":"node",
                                   high ? "VDD":"VSS",high));
    }
    // Two electrical stages, nine devices per polarity. Every full-width
    // row needs three fingers. Six equivalent fingers cannot remain together.
    auto cfg=h240(3);
    cfg.fixed_width_nm=5*57;
    auto groups=placement::components_for_h240(cell,3);
    require(groups.size()==2,"expected two whole stages");
    auto pool=placement::row_trail_candidates(cell,cfg,nullptr);
    require(!pool.empty(),"balanced trail decomposition missing");
    bool rejoined=false;
    std::set<std::string> distinct;
    for (const auto& p:pool) {
        std::set<std::string> ids;
        std::set<int> stage_rows;
        for (int r=0;r<3;++r) {
            auto row=n7::row_view(p,r);
            require(row.n.size()==3 && row.p.size()==3 && row.width==6,"wrong trail extent");
            for (const auto* band:{&row.n,&row.p}) {
                auto stripe=n7::stripe(*band);
                require(stripe.size()==7,"broken diffusion trail");
                for (size_t i=0;i<band->size();++i) {
                    auto& d=band->at(i);
                    require(ids.insert(d.fet.name).second,"duplicated finger");
                    if (d.fet.gate=="in") stage_rows.insert(r);
                    if (i && d.fet.gate!=band->at(i-1).fet.gate) rejoined=true;
                    require(d.x==2*int(i),"overlapping or off-grid finger");
                }
            }
            n7::RowGeometry g;
            n7::draw(g,row,{});
            std::string failure;
            require(n7::budget_od(g,row,failure),"trail violated OD budget");
        }
        require(ids.size()==cell.devices.size() && stage_rows.size()>1,"lost or confined fingers");
        std::string stripe_key;
        for (const auto& d:p.n) stripe_key+=d.fet.gate+(d.flipped?"<":">");
        distinct.insert(stripe_key);
    }
    require(rejoined && distinct.size()>1,"no alternative cross-stage trail joins");
    PlacementFeedback accept{std::chrono::steady_clock::now()+std::chrono::seconds(5),
                             [](const Placement&){return true;}};
    // Pass an observed gate landing on an actual device-level candidate back
    // through the same physical screening interface used by block placements.
    bool repaired_trail=false;
    for (const auto& p:pool) {
        const auto& d=p.n.front();
        placement::RouteConflict conflict{1,{{d.fet.gate,0,d.x+1,n7::global_track(d.row,4),1,true,{}}}};
        auto changes=accept.repair_candidates(cell,cfg,p,conflict,{},accept.deadline);
        repaired_trail=std::any_of(changes.begin(),changes.end(),[&](const auto& change) {
            return change.inputs && change.placement.from_row_trails && change.placement.width==p.width;
        });
        if (repaired_trail) break;
    }
    require(repaired_trail,"device-trail conflict did not produce a screened repair");
    require(place(cell,cfg,&accept).width==6,"whole-block count excluded valid fixed-width placement");
    cfg.fixed_width_nm-=57;
    require(placement::row_trail_candidates(cell,cfg,nullptr).empty(),"overfilled fixed width");
    cfg.rows=1; cfg.fixed_width_nm=0;
    require(!placement::row_trail_candidates(cell,cfg,nullptr).empty(),"missing one-row trail orders");
    accept.cancelled=[] {return true;};
    require(placement::row_trail_candidates(cell,cfg,&accept).empty(),"ignored cancellation");
}

void split_gate_trails() {
    Cell cell{"split",{"u","v","w","out"},{}};
    // The two n-only and two p-only gate occurrences force separate PO
    // domains at the device-count bound. Swapping D/S on the second copy
    // exercises electrically equivalent fingers with different CDL polarity.
    for (int i=0;i<2;++i) for (bool high:{false,true}) {
        std::string rail=high ? "VDD":"VSS";
        for (std::string gate:{"u",high ? "v":"w"}) {
            auto f=fet(cell.devices.size(),"out",gate,rail,high);
            if (i) std::swap(f.source,f.drain);
            cell.devices.push_back(f);
        }
    }
    auto cfg=h240(2);
    cfg.fixed_width_nm=4*57;
    auto pool=placement::row_trail_candidates(cell,cfg,nullptr);
    require(!pool.empty(),"split gates excluded from minimum-width candidates");
    for (const auto& p:pool) {
        int split=0;
        for (int r:{0,1}) {
            auto row=n7::row_view(p,r);
            auto low=n7::stripe(row.n),high=n7::stripe(row.p);
            for (int x:{1,3}) split+=low.at(x)!=high.at(x);
        }
        require(p.width==4 && split>=2,"lost independent N/P gate domains");
    }
}

void repeated_cones() {
    Cell cell{"slices",{"control"},{}};
    for (int i=0;i<4;++i) {
        auto suffix=std::to_string(i);
        auto input="input"+suffix, state="state"+suffix, output="output"+suffix;
        cell.pins.insert(cell.pins.end(),{input,output});
        for (bool high:{false,true}) {
            std::string rail=high ? "VDD":"VSS";
            cell.devices.push_back(fet(cell.devices.size(),state,input,rail,high));
            cell.devices.push_back(fet(cell.devices.size(),output,state,rail,high));
            cell.devices.push_back(fet(cell.devices.size(),output,"control",rail,high));
        }
    }
    auto labels=placement::repeated_port_cones(cell);
    std::set<int> copies(labels.begin(),labels.end());
    require(copies.size()==4 && *copies.begin()>=0,"shared control collapsed independent slices");
    for (int i=0;i<24;++i) require(labels[i]==labels[6*(i/6)],"split a local cone");
    auto renamed=cell;
    std::map<std::string,std::string> nets;
    auto rename=[&](std::string& net) {
        if (net!="VSS" && net!="VDD") net=nets.emplace(net,"n"+std::to_string(nets.size())).first->second;
    };
    for (auto& pin:renamed.pins) rename(pin);
    for (auto& f:renamed.devices) {
        rename(f.gate); rename(f.drain); rename(f.source);
        std::swap(f.source,f.drain);
    }
    std::reverse(renamed.devices.begin(),renamed.devices.end());
    auto other=placement::repeated_port_cones(renamed);
    std::reverse(other.begin(),other.end());
    for (size_t i=0;i<labels.size();++i) for (size_t j=0;j<i;++j)
        require((other[i]==other[j])==(labels[i]==labels[j]),"cone membership depends on spelling or order");
    auto pool=placement::row_trail_candidates(renamed,h240(4),nullptr);
    require(!pool.empty(),"missing repeated-cone placements");
    for (const auto& p:pool) {
        std::array<std::set<int>,4> rows;
        for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band)
            rows[std::stoi(d.fet.name.substr(1))/6].insert(d.row);
        for (const auto& slice:rows)
            require(slice.size()==2 && *slice.rbegin()==*slice.begin()+1,"slice escaped adjacent rows");
    }
}

void global_dispatch() {
    auto cfg=h240();
    Cell cell{"dispatch",{},{fet(0,"X","A","VSS"),fet(1,"X","A","VDD",true),
                             fet(2,"Y","A","VSS"),fet(3,"Y","A","VDD",true)}};
    auto run=[&] {
        PlacementFeedback feedback{std::chrono::steady_clock::now()+std::chrono::seconds(10),
                                   [](const Placement&){return true;}};
        return place(cell,cfg,&feedback);
    };
    auto a=run(), b=run();
    require(a.packed_rows && devices(a)==devices(b) && a.width==b.width,"default SA dispatch or seed");
    cfg.global_placer="z3";
    auto legacy=run();
    require(!legacy.packed_rows && legacy.width==2 && legacy.n.size()==2 && legacy.p.size()==2,
            "legacy Z3 assembly did not dispatch");
}

void covered_single_row_vias() {
    using n7::NetRelation;
    // A one-CPP diagonal has a 37 nm by 20 nm edge gap. Only a real
    // narrow stem and known ownership admit this corner of the grid.
    const int width=8*n7::pitch;
    auto a=n7::footprint(4,2,2,width,n7::height);
    auto b=n7::footprint(6,4,2,width,n7::height);
    auto ma=n7::footprint(4,2,3,width,n7::height);
    auto mb=n7::footprint(6,4,3,width,n7::height);
    for (auto relation:{NetRelation::Same,NetRelation::Different}) {
        require(n7::track_conflict(a,b,relation,&ma,nullptr),"missing M1 coverage on second via");
        auto short_pad=mb;
        short_pad.bottom=b.bottom+1;
        require(n7::track_conflict(a,b,relation,&ma,&short_pad),"partial M1 coverage on diagonal");
        for (int s:n7::via0_shifts) for (int t:n7::via0_shifts)
            require(n7::native_via_pair_ok(4,2,s,6,4,t,relation),"lost covered VIA0 diagonal");
    }
    require(n7::track_conflict(a,b,NetRelation::Unknown,&ma,&mb),"unknown owner lost its halo");
    require(!n7::native_via_pair_ok(4,2,0,6,2,0,NetRelation::Different) &&
             n7::native_via_pair_ok(4,2,-5,6,2,5,NetRelation::Different),
            "facing VIA0s require both outward biases");

    // Exactly two available stems and two pins on adjacent M0 tracks.
    // The fast sparse seed fails. Both native searches must be able to
    // materialize the diagonal, including a single joint cut plan.
    Placement p{{},{},2};
    auto check=[](const Placement& layout,const std::vector<NetRoute>& nets) {
        std::vector<const NetRoute*> owners;
        for (const auto& n:nets) owners.push_back(&n);
        auto plan=n7::plan_cuts(owners,n7::width(layout));
        if (plan.violations || plan.via_offsets.size()!=2) return false;
        const auto& first=plan.via_offsets.begin()->first;
        const auto& last=plan.via_offsets.rbegin()->first;
        return last.first-first.first==2 && std::abs(last.second-first.second)==2;
    };
    std::vector<n7::ChannelNet> jobs{{"X",true,{{{0,2}}}},{"Y",true,{{{2,4}}}}};
    require(n7::route_channel(p,jobs,1000,nullptr,0,nullptr,check,false,n7::ChannelVias::Sparse).empty(),
            "sparse probe unexpectedly allowed diagonal");
    require(n7::route_channel(p,jobs,1000,nullptr,0,nullptr,check).size()==2,
            "channel solver excluded a covered VIA0 diagonal");
    std::vector<routing_detail::Job> fixed{{"X",{{{0,2,0}}},true,{}},{"Y",{{{2,4,0}}},true,{}}};
    require(routing_detail::single_row_trunks(p,fixed,check),"trunk solver excluded a different-net diagonal");
    p.width=6;
    std::vector<routing_detail::Job> same{{"Z",{{{2,2,0}},{{4,4,0}}},true,{}}};
    require(routing_detail::single_row_trunks(p,same,check),"trunk solver excluded a same-net diagonal");
}

void fixed_band_assignment() {
    // Four separate components. Each row has room for one N and one P
    // singleton at a common gate, but not for two full-width rectangles.
    Cell cell{"bands",{},{fet(0,"N0","a","VSS"),fet(1,"P0","a","VDD",true),
                          fet(2,"N1","b","VSS"),fet(3,"P1","b","VDD",true)}};
    require(placement::components_for_h240(cell,2).size()==4,"expected four unpaired blocks");
    auto cfg=h240();
    cfg.fixed_width_nm=3*57;
    auto rigid=[&]() -> std::optional<Placement> {
        PlacementFeedback feedback{Config::Clock::now()+std::chrono::seconds(5),
            [](const Placement& p) {return !p.from_row_trails;}};
        try {
            return place(cell,cfg,&feedback);
        } catch (const std::runtime_error& e) {
            if (std::string(e.what())!="all eligible placement producers exhausted") throw;
            return {};
        }
    };
    auto p=rigid();
    require(p && p->packed_rows && n7::width(*p)==2*cfg.fixed_width_nm,
            "whole-block SA pruned a shared-gate fixed-width placement");
    for (int r:{0,1}) {
        auto row=n7::row_view(*p,r);
        require(row.n.size()==1 && row.p.size()==1 && row.n[0].x==0 && row.p[0].x==0 &&
                row.n[0].fet.gate==row.p[0].fet.gate,"bad shared-gate fixed-width column");
    }
    cfg.global_placer="z3";
    require(!rigid(),"non-overlapping block placer cannot stack separate blocks");
    cfg.global_placer="sa";
    cell.devices[1].gate="c";
    require(!rigid(),"stacked different gates from separate blocks");
    cell.devices[1].gate="a";
    cell.devices.push_back(fet(4,"N2","c","VSS"));
    require(!rigid(),"overfilled a fixed-width N band");
}

void row_ranking() {
    // With identical block widths and mutually distinct signal ends, a
    // 4:2 or 5:1 partition makes the widest row longer than a 3:3 split.
    Cell cell{"rows",{},{}};
    for (int i=0;i<6;++i) for (bool p:{false,true})
        cell.devices.push_back(fet(2*i+p,"Q"+std::to_string(i),"A",p ? "VDD" : "VSS",p));
    auto cfg=h240();
    cfg.global_placer="z3"; // observe the ranked assignment before SA migration
    PlacementFeedback feedback{std::chrono::steady_clock::now()+std::chrono::seconds(10),
                               [](const Placement&){return true;}};
    const auto p=place(cell,cfg,&feedback);
    for (int r:{0,1}) require(n7::row_view(p,r).n.size()==3,"row ranking lost width balance");
}

void multirow_assignment() {
    // Independent N/P blocks on a signal chain. Equal-width rows can place
    // each contiguous segment adjacent, so only nrows-1 nets need cross rows.
    for (int rows:{3,4}) {
        std::vector<Placement> blocks;
        for (int i=0;i<rows*9;++i) {
            Placement p{{},{},2};
            for (bool high:{false,true}) {
                auto f=fet(2*i+high,"q"+std::to_string(i+1),"q"+std::to_string(i),high ? "VDD" : "VSS",high);
                (high ? p.p : p.n).push_back({f,0,false});
            }
            blocks.push_back(std::move(p));
        }
        PlacementFeedback budget{std::chrono::steady_clock::now()+std::chrono::seconds(2),{}};
        auto partitions=placement::ranked_row_assignments(blocks,rows,&budget);
        require(!partitions.empty(),"large assignment produced no seed before its deadline");
        std::vector<int> loads(rows);
        for (int r:partitions.front()) ++loads.at(r);
        require(*std::min_element(loads.begin(),loads.end())==9,"unbalanced multirow seed");
        require(partitions==placement::ranked_row_assignments(blocks,rows,nullptr),"nondeterministic row beam");
        for (const auto& v:partitions)
            require(std::set<int>(v.begin(),v.end()).size()==size_t(rows),"unoccupied physical row");
        budget.cancelled=[] {return true;};
        require(placement::ranked_row_assignments(blocks,rows,&budget).empty(),"row assignment ignored cancellation");
    }

    // Five eight-finger complementary bundles and one four-finger bundle.
    // With the bundles intact, the minimum peak is 16, above floor(44/4)+3.
    Cell bank{"unequal",{},{}};
    std::vector<Placement> bundles;
    for (int b=0;b<6;++b) {
        int fingers=b==5 ? 4:8;
        Placement p{{},{},2*fingers};
        for (bool high:{false,true}) for (int i=0;i<fingers;++i) {
            auto f=fet(bank.devices.size(),b<4 ? "out":"mid",b<4 ? "mid":"in",high ? "VDD":"VSS",high);
            bank.devices.push_back(f);
            (high ? p.p:p.n).push_back({f,2*i,bool(i%2)});
        }
        bundles.push_back(std::move(p));
    }
    auto seeds=placement::ranked_row_assignments(bundles,4,nullptr);
    require(!seeds.empty(),"target load treated as a hard constraint");
    std::array<int,4> loads{};
    for (size_t b=0;b<bundles.size();++b) loads.at(seeds.front().at(b))+=bundles[b].p.size();
    require(*std::max_element(loads.begin(),loads.end())==16,"lost the feasible minimum bundle peak");
    auto groups=placement::components_for_h240(bank,4);
    require(groups.size()==8,"parallel input and output stages did not stripe over four rows");
    PlacementFeedback feedback{std::chrono::steady_clock::now()+std::chrono::seconds(10),
                               [](const Placement&){return true;}};
    auto placed=place(bank,h240(4),&feedback);
    require(placed.packed_rows && placed.p.size()+placed.n.size()==88,"four-row assembly lost a finger");
}

void single_row_blocks() {
    Cell cell{"cascade",{"a","q"},{}};
    for (int i=0;i<5;++i) for (bool high:{false,true})
        cell.devices.push_back(fet(2*i+high,i==4 ? "q":std::to_string(i),
                                   i==0 ? "a":std::to_string(i-1),high ? "VDD":"VSS",high));
    auto p=place(cell,h240(1));
    for (const auto* side:{&p.n,&p.p}) {
        auto stripe=n7::stripe(*side);  // rejects inconsistent diffusion sharing
        require(side->size()==5 && !stripe.empty(),"single-row assembly lost a stage");
        for (auto d:*side) require(d.row==0 && d.x>=0 && d.x+2<=p.width,"invalid one-row block extent");
    }
    require(p.width==18,"single-row minimum-width block joins");
}

void enclosed_od_contract() {
    Placement shape{{},{},18};
    auto add=[&](int pos,bool high) {
        auto& band=high ? shape.p:shape.n;
        band.push_back({fet(band.size(),"sd","gate","sd",high),pos,false});
    };
    auto both=[&](bool expected) {
        std::string reason;
        for (int i:{0,1}) {
            require(n7::local_od_ok(shape,reason)==expected,"enclosed OD classification in either orientation");
            if (!i) for (auto* side:{&shape.n,&shape.p}) for (auto& d:*side) {
                d.x=shape.width-d.x-2;d.flipped=!d.flipped;
            }
        }
    };
    add(2,false);
    both(true); // recessed actual device, open flanks and absent upper band
    shape.n.clear();
    add(0,false);add(4,false);
    both(false); // one missing device leaves overlapping printed ends
    PlacementFeedback f{Config::Clock::now()+std::chrono::seconds(1),{}};
    Cell cell{"od",{},{}};
    require(placement::sa_candidates(cell,{{shape},{}},{0,1},h240(),f,1,2,{}).empty(),
            "invalid/empty archive entered rigid packing");
    shape.n.clear();
    add(0,false);add(16,false);
    std::string reason;
    n7::RowGeometry printed;
    n7::draw_od(printed,n7::stripe(shape.n),{});
    auto obstructed=printed;
    obstructed.box(84,2,n7::x(4),60,n7::x(14),106);
    require(!n7::enclosed_od_ok(shape,obstructed,reason),"immutable MP failed to block filler centres");
    auto tiles=n7::tile_od(printed,shape);
    require(tiles[0].size()>2,"positive control requires a real FILL3 tile");
    both(true);
    for (int c=4;c<=12;c+=2) add(c,true);
    both(false); // every eligible centre obstructed by an opposite-band device
    std::reverse(shape.n.begin(),shape.n.end());
    std::reverse(shape.p.begin(),shape.p.end());
    for (auto* band:{&shape.n,&shape.p}) for (auto& d:*band)
        d.fet.drain=d.fet.source="renamed";
    both(false);
}

void producer_service() {
    using namespace placement;
    using Clock=Config::Clock;
    PlacementFeedback feedback{Clock::now()+std::chrono::seconds(2),{}};
    std::promise<void> first,second_ready;
    auto waiting=second_ready.get_future();
    auto started=first.get_future().share();
    int calls=0;
    feedback.try_route=[&](const Placement& p) {
        if (!calls++) {
            first.set_value();
            require(waiting.wait_until(feedback.deadline)==std::future_status::ready,"slow producer failed to publish");
        }
        return p.width==4;
    };
    auto slow=[&](const PlacementFeedback& budget,const Publish& publish) {
        if (started.wait_until(budget.deadline)==std::future_status::ready) {
            publish({Placement{{},{},4}});
            second_ready.set_value();
        }
    };
    auto fast=[](const PlacementFeedback&,const Publish& publish) {
        publish(std::vector<Placement>(32,Placement{{},{},2}));
    };
    auto empty=[](const PlacementFeedback&,const Publish& publish){publish({});};
    auto accepted=service_producers(feedback,{slow,empty,fast});
    require(accepted && accepted->width==4 && calls==2,"ready producer blocked behind slow/empty producer");

    // A connected forest goes to physical checks even when narrower
    // partial proposals are ready. A failed print must leave those live.
    std::vector<int> order;
    feedback.try_route=[&](const Placement& p) {
        order.push_back(p.width);
        return p.width==6;
    };
    auto mixed=[](const PlacementFeedback&,const Publish& publish) {
        Placement short_one{{},{},6},complete{{},{},8};
        complete.route_seeds=std::make_shared<const std::vector<NetRoute>>(
            std::vector<NetRoute>{{"signal",{},{},{0,0,-1},true}});
        publish({short_one,complete});
    };
    auto retained=service_producers(feedback,{mixed});
    require(retained && order==std::vector<int>({8,6}),"complete forest and fallback order");

    // Preserve a verified wider candidate while its competitor runs out of time.
    feedback.deadline=Clock::now()+std::chrono::milliseconds(50);
    feedback.try_route=[](const Placement&){return true;};
    feedback.refinement_floor=0;
    auto expires=[](const PlacementFeedback& f,const Publish&) {
        while (!f.cancelled()) std::this_thread::yield();
    };
    require(service_producers(feedback,{expires,fast})->width==2,"incumbent lost at cancellation");
    Cell part{"timeout",{},{}};
    for (int i=0;i<18;++i) part.devices.push_back(fet(i,"left","g","right",i%2));
    feedback.deadline=Clock::now()+std::chrono::seconds(1);
    feedback.try_route={};
    auto recovered=local_candidates(part,part,h240(1),&feedback);
    require(Clock::now()<feedback.deadline,"one-row local search consumed remaining routing time");
    auto alternate=row_trail_candidates(part,h240(1),&feedback);
    require(!recovered.empty() || !alternate.empty(),"local slice left no alternative order");
    feedback.deadline=Clock::now()-std::chrono::milliseconds(1);
    require(local_candidates(part,part,h240(1),&feedback).empty(),"expired one-row local solve did not yield");
    auto cfg=h240(1);
    cfg.seconds=0;cfg.start_budget();
    require(cfg.deadline==Clock::time_point::max(),"unlimited 1R deadline");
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
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    require(!n7::block_contacts_feasible(n7::block_diffusions(cell,tight),end),
            "tight MD conflict fixture is feasible");
    auto candidates=placement::euler_candidates(cell,cell,end);
    require(!candidates.empty(),"failed to recover from tight MD conflict");
    for (const auto& p:candidates)
        require(n7::block_contacts_feasible(n7::block_diffusions(cell,p),end),"accepted infeasible MD layout");
}

void dense_euler_contacts() {
    // Two series pairs in parallel, their dual pull-up, and an output inverter.
    Cell part{"dense",{"A","B","C","D","Z"},{
        fet(0,"X","A","L"),fet(1,"L","B","VSS"),fet(2,"X","C","R"),fet(3,"R","D","VSS"),
        fet(4,"Z","X","VSS"),fet(5,"VDD","A","J",true),fet(6,"VDD","B","J",true),
        fet(7,"J","C","X",true),fet(8,"J","D","X",true),fet(9,"Z","X","VDD",true)}};
    Cell whole=part;
    for (const char* g:{"A","B","C","D"})
        whole.devices.push_back(fet(int(whole.devices.size()),"Y",g,"VSS"));
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    auto pool=placement::euler_candidates(part,whole,end);
    size_t full=0,wider_full=0;
    for (const auto& p:pool) {
        require(n7::block_contacts_feasible(n7::block_contacts(whole,p,false),end),
                "Euler returned a layout with infeasible mandatory contacts");
        if (n7::block_contacts_feasible(n7::block_contacts(whole,p,true),end)) {
            ++full;
            wider_full+=p.width>10;
        }
    }
    require(pool.size()<=4 && full>=2 && wider_full>=2,"dense 10T stage lost wider full-contact faces");
    require(pool.size()-full<=2,"too many faces depend on cross-block PO sharing");

    auto isolated=placement::euler_candidates(part,part,end);
    require(isolated.size()>=2,"failed to recover dense stage without cross-block PO sharing");
    for (const auto& p:isolated)
        require(n7::block_contacts_feasible(n7::block_contacts(part,p,true),end),
                "a mandatory gate was treated as escapable");
}
void paired_route_feedback() {
    Config cfg=h240();
    cfg.negotiated_routing=false;
    Placement p{{},{},12};
    Cell cell{"paired",{"g"},{}};
    for (int r:{0,1}) for (bool high:{false,true}) for (int x=0;x<12;x+=2) {
        const std::string rail=high ? "VDD" : "VSS";
        auto net="branch"+std::to_string(x/4);
        auto d=fet(int(cell.devices.size()),x%4 ? net : rail,"g",x%4 ? rail : net,high);
        (high ? p.p:p.n).push_back({d,x,false,r});
        cell.devices.push_back(std::move(d));
    }
    PlacementFeedback feedback{std::chrono::steady_clock::time_point::max(),{}};
    placement::RouteConflict witness{1,{{"branch1",0,6,n7::global_track(1,4),1,true,{"g"}}}};
    std::optional<std::string> saved;
    if (auto old=std::getenv("STDGEN_JOINT_FEEDBACK")) saved=old;
    setenv("STDGEN_JOINT_FEEDBACK","0",1);
    auto baseline=feedback.repair_candidates(cell,cfg,p,witness,{},feedback.deadline);
    setenv("STDGEN_JOINT_FEEDBACK","1",1);
    auto candidates=feedback.repair_candidates(cell,cfg,p,witness,{},feedback.deadline);
    if (saved) setenv("STDGEN_JOINT_FEEDBACK",saved->c_str(),1);
    else unsetenv("STDGEN_JOINT_FEEDBACK");
    require(!baseline.empty() && candidates.size()>baseline.size() &&
            candidates.front().demand==baseline.front().demand,"paired search displaced incumbent choice");
    auto devices=[](const Placement& q) {
        std::multiset<std::tuple<std::string,std::string,std::string,std::string,bool>> result;
        for (auto band:{&q.n,&q.p})
            for (const auto& d:*band)
                result.emplace(d.fet.name,d.fet.drain,d.fet.gate,d.fet.source,d.fet.pmos);
        return result;
    };
    const auto original=devices(p);
    bool common=false;
    for (const auto& c:candidates) {
        require(devices(c.placement)==original && c.placement.width==p.width,
                "paired feedback changed netlist or footprint");
        auto row=n7::row_view(c.placement,1);
        auto lower=n7::stripe(row.n),upper=n7::stripe(row.p);
        if (lower.at(6)=="branch1" || upper.at(6)=="branch1") continue;
        require(lower.at(6)==upper.at(6),"paired edit broke diffusion alignment");
        common=true;
    }
    require(common && n7::stripe(n7::row_view(p,1).p).at(6)=="branch1","paired edit missing or mutated parent");
}
}
int main() {
    regroup_checks();
    exchange_checks();
    contraction_checks();
    diffusion_seams();
    enclosed_od_contract();
    producer_service();
    route_feedback_loop();
    contact_feedback_candidates();
    paired_route_feedback();
    setenv("STDGEN_SEED","1",1);
    area_seeds();
    cone_reuse();
    tile_partition();
    fusion_partition();
    rail_loads();
    partitions();
    red_net_stages();
    boundary_contours();
    right_fill();
    euler();
    euler_supply_faces();
    contact_filter();
    dense_euler_contacts();
    physical_branch_demand();
    diffusion_phase_search();
    repeated_series_trails();
    paired_diffusion_walks();
    check_column_seam();
    check_column_permutation();
    paired_rail_balance();
    paired_multirow();
    paired_rail_stops();
    paired_leaf_walks();
    mutable_trails();
    split_gate_trails();
    repeated_cones();
    sa_packing();
    multirow_sa_dispatch();
    width_cohorts();
    asymmetric_row_edges();
    sa_band_packing();
    sa_row_migration();
    sa_seams();
    global_dispatch();
    covered_single_row_vias();
    fixed_band_assignment();
    row_ranking();
    multirow_assignment();
    single_row_blocks();
    std::cout<<"PASS rail loads, red-net partitions, Euler contacts and supply faces, row ranking, SA band packing and migration, printed seams, row-aware trails, repeated cones and Z3 fallback\n";
}
