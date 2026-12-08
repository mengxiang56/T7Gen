#include "tech/tsmc7/gate_coloring.hpp"
#include <iostream>
#include <stdexcept>
#include <random>

using stdgen::n7::GateContext;
using stdgen::n7::GateSites;
using stdgen::n7::GateVia;

static void require(bool condition, const char* description) {
    if (!condition) throw std::runtime_error(description);
}

int main() {
    using namespace stdgen::n7;
    // Compare the spatial sweep with exhaustive two-coloring on small layouts.
    std::mt19937 rng(27);
    for (int trial=0;trial<250;++trial) {
        std::vector<GateVia> holes;
        for (int i=0;i<8;++i) {
            int kind=rng()%3;
            holes.push_back({int(rng()%1000),int(rng()%480),kind ? 20 : 16,kind==2 ? 54 : kind ? 20 : 16});
        }
        bool possible=false;
        for (int mask=0;!possible && mask<128;++mask) {
            bool valid=true;
            for (int i=0;i<8 && valid;++i) for (int j=0;j<i;++j)
                if ((((mask>>i)^(mask>>j))&1)==0 && vg_edge(holes[i],holes[j])) valid=false;
            possible=valid;
        }
        require(vg_bipartite(holes)==possible,"spatial coloring must match full conflict graph");
    }
    require(vg_edge({0,0,16,16},{215,0,16,16}),"square edge below 92 nm");
    require(!vg_edge({0,0,16,16},{216,0,16,16}),"square edge at 92 nm");
    require(!vg_edge({0,0,20,54},{228,0,20,54}),"horizontal boundary spacing of two bars");
    require(!vg_bipartite({{0,0,16,16},{114,0,16,16},{57,80,16,16}}),"odd triangle");

    // The ND4D2 witness passes the self/two-tap model. A logic neighbor
    // with a noncontiguous rail landing pattern closes a VG odd cycle.
    GateContext released(stdgen::Placement{});
    released.w=1140;
    released.rails={{456,34,20,20},{114,446,20,20},{342,446,20,20},
                    {570,446,20,20},{798,446,20,20},{1026,446,20,20}};
    GateSites issued={{15,6},{1,4},{11,4},{14,4},{3,6},{9,6},{5,4}};
    require(released.valid(issued),"legacy tap probes admit the issued layout");
    released.library_neighbors=true;
    require(!released.valid(issued),"irregular rail occupancy detects the issued odd cycle");

    // Two extracted uncolored contact patterns. Identical rail populations on
    // both rows in the first example, staggered power contacts in the second.
    GateContext a(stdgen::Placement{});
    a.w=1140;
    for (int cx=114;cx<=1026;cx+=228)
        for (int cy:{34,446}) a.rails.push_back({cx,cy,20,20});
    GateSites gates={{1,6},{3,6},{5,6},{7,6},{9,6},{11,6},{13,4},{15,4}};
    require(!a.valid(gates,false),"isolated odd cycle");
    GateSites md={{2,2},{2,8},{6,2},{6,8},{10,2},{10,8},{14,2},{14,6}};
    std::vector<GateVia> original_md;
    for (auto [c,t]:md) original_md.push_back({x(c),y(t),16,16});
    require(!assign_gates(a,gates,original_md).valid,"fixed diffusion family exhausts this contact pattern");
    stdgen::Placement changed;
    require(try_md_family(a,gates,md,changed),"mixed square via families preserve the metal tree");
    require(std::find(md.begin(),md.end(),changed.diffusion_vg_site)!=md.end(),"migration uses a real MD landing");
    for (size_t i=0;i<gates.size();++i) gates[i].second=i%2 ? 4 : 6;
    require(a.valid(gates),"alternating legal contacts");

    GateContext b(stdgen::Placement{});
    b.w=1596;
    for (int cx=114;cx<=1482;cx+=456) b.rails.push_back({cx,34,20,20});
    for (int cx=228;cx<=1368;cx+=228) b.rails.push_back({cx,446,20,20});
    gates={{1,6},{3,4},{5,4},{7,6},{9,6},{11,4},{13,4},{15,6},{17,6},{19,4},{21,4},{23,6}};
    require(b.valid(gates,false) && !b.valid(gates),"conflict only after abutment");
    std::vector<GateVia> diffusion;
    for (auto [c,t]:GateSites{{0,8},{4,2},{4,8},{8,8},{12,2},{12,8},{16,8},{20,2},{20,8},{24,8}})
        diffusion.push_back({x(c),y(t),16,16});
    auto assignment=assign_gates(b,gates,diffusion);
    require(assignment.valid && !assignment.vd.empty(),"assign square landing to the alternate family");
    GateSites vg;
    for (auto [c,t]:gates) {
        if (std::binary_search(assignment.vd.begin(),assignment.vd.end(),c))
            diffusion.push_back({x(c),y(t),16,16});
        else vg.emplace_back(c,t);
    }
    require(b.valid(vg) && vg_bipartite(diffusion),"both selected families are colorable");
    std::cout<<"VG and VD contact checks passed\n";
}
