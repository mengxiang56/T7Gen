#include "tech/tsmc7/pin_landing.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include "tech/tsmc7/paired_diffusion.hpp"
#include "tech/tsmc7/dual_trails.hpp"
#include "tech/tsmc7/block_order.hpp"
#include <stdexcept>

using namespace stdgen;
using namespace stdgen::n7;

static void require(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}

int main() {
    RowGeometry locked;
    locked.box(31,256,77,20,151,260);
    locked.box(31,256,77,460,151,700);
    locked.box(159,250,94,100,134,140);
    locked.box(51,250,94,580,134,620);
    locked.box(33,316,64,600,112,900);
    auto packed=pack_column_stems(locked,2280,2);
    require(packed && packed->boxes[0].top==240 && packed->boxes[1].bottom==480 &&
            packed->boxes[4].bottom==600 && packed->boxes[4].top==900,
            "column repair did not preserve frozen upper metal");
    locked.box(51,250,94,480,134,520);
    require(!pack_column_stems(locked,2280,2),"infeasible enclosure should reject column repair");
    RowGeometry phase;
    for (int z:{3,4,5}) for (int col:{2,4}) phase.boxes.push_back(footprint(col,4,z,2280,960));
    phase.boxes.push_back({51,250,200,200,240,240});
    align_vertical_masks(phase);
    require(phase.boxes[0].mask==255 && phase.boxes[1].mask==256,"keep M1-only phase");
    phase.boxes.push_back(footprint(2,4,7,2280,960));
    const auto before=phase.boxes;
    for (int pass=0;pass<2;++pass) {
        align_vertical_masks(phase);
        for (size_t i=0;i<before.size();++i) {
            const auto& a=before[i];const auto& b=phase.boxes[i];
            require(a.layer==b.layer && a.left==b.left && a.bottom==b.bottom &&
                    a.top==b.top && a.right==b.right,"mask alignment changed printed geometry");
            require(b.mask==(i<4 ? 511-a.mask:a.mask),"M1 and VIA1 must change phase together once");
        }
    }
    const Rectangle bar{32,255,0,0,368,40};
    for (int mask:{255,256}) {
        const int limit=mask==bar.mask ? 200:120;
        auto corner=[&](int dx,int dy){
            Rectangle other{32,mask,368+dx,40+dy,736+dx,80+dy};
            require(track_conflict(bar,other)==track_conflict(other,bar),"symmetric M2 corner spacing");
            return track_conflict(bar,other);
        };
        require(corner(limit-1,limit-1) && corner(0,limit-1) && corner(limit-1,0),
                "M2 projected corner spacing includes zero PRL");
        require(!corner(limit,limit-1) && !corner(limit-1,limit),"exact M2 corner limit is legal");
        const Rectangle other{32,mask,456,200,824,240};
        require(legal_m2_corners({bar,other})==(mask!=bar.mask),"same-net corner uses mask spacing");
        require(legal_m2_corners({bar,other,{32,255,240,0,608,40}}),
                "an interior pad end on a continuous run is not a printed corner");
    }
    Cell repeated{"parallel",{},{}};
    for (int i=0;i<5000;++i) for (bool pmos:{false,true}) {
        std::string rail=pmos ? "VDD" : "VSS";
        Fet f{(pmos ? "P" : "N")+std::to_string(i),rail,"I","Z",pmos ? "VPP" : "VBB",pmos,2};
        if (i%3) std::swap(f.source,f.drain);
        repeated.devices.push_back(std::move(f));
    }
    auto order=paired_diffusion(repeated,true);
    require(order && order->width==10000,"two rows at the device-count bound");
    std::set<std::string> instances;
    for (const auto* row:{&order->n,&order->p}) {
        std::string tail=row==&order->p ? "VDD" : "VSS";
        for (const auto& d:*row) {
            require((d.flipped ? d.fet.source : d.fet.drain)==tail,"shared diffusion must agree");
            instances.insert(d.fet.name);
            tail=d.flipped ? d.fet.drain : d.fet.source;
        }
    }
    require(instances.size()==repeated.devices.size(),"preserve every MOS instance");
    repeated.devices.front().gate="A";
    require(!paired_diffusion(repeated),"unbalanced gates require the general placement search");
    // A three-edge star has four odd vertices. Both polarities must share
    // exactly two islands even when the internal net names are unrelated.
    Cell star{"unrelated_name",{},{}};
    for (int i=0;i<3;++i) for (bool pmos:{false,true}) {
        auto id=std::to_string(i);
        std::string side=pmos ? "P" : "N";
        star.devices.push_back({side+id,side+"leaf"+id,"in"+id,pmos ? "VDD" : "VSS",
                                pmos ? "VPP" : "VBB",pmos,2});
    }
    auto trails=dual_trails(star);
    require(!trails.empty(),"two-island cover for unique gate-labelled branches");
    for (const auto& placement:trails) {
        require(width(placement)==diffusion_lower_bound(star),"two-island physical width");
        std::set<std::string> names;
        for (const auto* row:{&placement.n,&placement.p}) {
            for (size_t i=0;i<row->size();++i) {
                const auto& current=(*row)[i];
                names.insert(current.fet.name);
                if (i==0) continue;
                const auto& prev=(*row)[i-1];
                if (current.x==prev.x+2)
                    require((current.flipped ? current.fet.source : current.fet.drain)==
                            (prev.flipped ? prev.fet.drain : prev.fet.source),"continuous OD must agree");
                else require(current.x==prev.x+6,"two PODEs at the island seam");
            }
        }
        require(names.size()==star.devices.size(),"all devices in both trails");
    }
    std::vector<Placement> pieces;
    for (int i=0;i<3;++i) {
        Placement block{};block.width=2;
        block.n.push_back({star.devices[2*i],0,false});
        block.p.push_back({star.devices[2*i+1],0,false});
        pieces.push_back(block);
    }
    require(width(order_blocks(pieces))==diffusion_lower_bound(star),"optimal ordering of three star branches");
    // Independent enumeration of order and orientation. Measure HPWL
    // directly from all three terminal coordinates in the finished layout.
    auto score=[](const Placement& layout) {
        std::map<std::string,std::vector<int>> xs;
        for (auto row:{&layout.n,&layout.p}) for (const auto& d:*row) {
            xs[d.fet.gate].push_back(d.x+1);
            xs[d.fet.source].push_back(d.x+(d.flipped ? 0 : 2));
            xs[d.fet.drain].push_back(d.x+(d.flipped ? 2 : 0));
        }
        int wire=0;
        for (const auto& [name,v]:xs) if (name!="VDD" && name!="VSS") {
            auto [lo,hi]=std::minmax_element(v.begin(),v.end());
            wire+=*hi-*lo;
        }
        return std::pair<int,int>{layout.width,wire};
    };
    pieces.push_back(pieces.front());
    pieces.back().p[0].fet.gate=pieces.back().n[0].fet.gate="in2";
    std::array<int,4> indices{{0,1,2,3}};
    auto optimum=std::make_pair(1000,1000);
    do {
        for (int mask=0;mask<16;++mask) {
            Placement candidate{};
            std::array<std::string,2> right{};
            for (int i=0;i<4;++i) {
                const auto& block=pieces[indices[i]];
                bool flipped=(mask>>i)&1;
                std::array<std::string,2> left;
                for (const auto* row:{&block.n,&block.p}) {
                    const auto& fet=row->front().fet;
                    left[fet.pmos]=flipped ? fet.source : fet.drain;
                }
                if (i && left!=right) candidate.width+=4;
                for (const auto* row:{&block.n,&block.p}) {
                    const auto& fet=row->front().fet;
                    right[fet.pmos]=flipped ? fet.drain : fet.source;
                    (fet.pmos ? candidate.p : candidate.n).push_back({fet,candidate.width,flipped});
                }
                candidate.width+=2;
            }
            optimum=std::min(optimum,score(candidate));
        }
    } while (std::next_permutation(indices.begin(),indices.end()));
    require(score(order_blocks(pieces))==optimum,"minimum width, then total signal span");
    star.devices.back().gate="different_gate";
    require(dual_trails(star).empty(),"incompatible gate labels must fall back");
    for (int track:{2,4,6,8}) {
        const auto bar=jumper(track,220,680,{track},1140);
        require((bar.cy-40)%80==0 && bar.mask==m2_track_mask(bar.cy),"isolated M2 grid and color");
    }
    constexpr int w=1140;
    auto edge=jumper(2,x(0),x(0),{2},w);
    require(edge.left==0 && edge.right==312,"full-length M2 jumper at the cell side");
    auto aligned=align_tips({148,992,140,255},w);
    require(aligned.left==80 && aligned.right==1040,"snap M2 tips on the in-cell grid");

    auto point=[](int col,int track,int z) {return Point{28*col,18*track,z,col};};
    NetRoute pin{"Q",{},{},point(16,8,3),true};
    pin.edges.emplace_back(point(12,8,1),point(16,8,1));
    pin.edges.emplace_back(point(16,8,2),point(16,8,3));
    NetRoute other{"internal",{},{},{0,0,-1},true};
    other.edges.emplace_back(point(0,8,1),point(2,8,1));
    other.edges.emplace_back(point(2,2,5),point(8,2,5));
    other.edges.emplace_back(point(12,2,3),point(12,4,3));
    Placement p{};p.width=16;
    auto options=pin_landings(p,{pin,other});
    require(!options.empty(),"reachable free column on a long M0 segment");
    for (auto& opt:options) {
        require(opt.net=="Q" && opt.track==8,"landing must stay on the original net");
        require(opt.column>2 && opt.column!=12 && opt.column!=16,"foreign or occupied column");
        require(opt.cy>=280 && opt.mask==m2_track_mask(opt.cy) && opt.mask!=m2_track_mask(y(2)),"opposite-mask escape on the far side of the jumper");
        require(x(opt.column)-156>=0 && x(opt.column)+156<=w,"M2 pin inside the cell");
    }
}
