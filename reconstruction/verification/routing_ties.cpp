// Fixed physical placements isolate A* and GA tie handling from the SMT model.
// The expected port coordinates occur in independent native debug GDS samples.
#include "../core.hpp"
#include <cstdlib>
#include <iostream>
#include <map>
#include <stdexcept>
#include <tuple>

namespace {
using namespace stdgen;
using Pins=std::map<std::string,std::pair<int,int>>;

std::vector<NetRoute> run(int seed,const Cell& cell,const Placement& placement,int rows) {
    ::setenv("STDGEN_SEED",std::to_string(seed).c_str(),1);
    Config cfg{};
    cfg.rows=rows; cfg.nppn=1; cfg.cpp=54;
    return route(cell,placement,cfg);
}
Pins pins(const std::vector<NetRoute>& nets) {
    Pins result;
    for (const auto& net:nets) {
        if (!net.connected || net.paths.empty()) throw std::runtime_error("incomplete route for "+net.name);
        if (net.pin.z==5) result.emplace(net.name,std::make_pair(net.pin.x,net.pin.y));
    }
    return result;
}
void check_nand() {
    const Cell cell{"NAND2",{"A","B","Y","VDD","VSS"},{}};
    const Placement p{
        {{{"MN0","Y","A","N","VSS",false,2},0,false},{{"MN1","N","B","VSS","VSS",false,2},2,false}},
        {{{"MP0","Y","A","VDD","VDD",true,2},0,true},{{"MP1","Y","B","VDD","VDD",true,2},2,false}},4};
    // All three have native wire cost 71. Repeating a seed must choose the same ports.
    for (const auto& [seed,expected]:std::map<int,Pins>{
        {1,{{"A",{54,180}},{"B",{54,108}},{"Y",{0,72}}}},
        {2,{{"A",{0,108}},{"B",{108,108}},{"Y",{54,144}}}},
        {17,{{"A",{54,108}},{"B",{54,72}},{"Y",{0,72}}}}}) {
        if (pins(run(seed,cell,p,1))!=expected || pins(run(seed,cell,p,1))!=expected)
            throw std::runtime_error("NAND2 equal-cost routing changed for seed "+std::to_string(seed));
    }
}
void check_buf() {
    const Cell cell{"BUF",{"A","Y","VDD","VSS"},{}};
    Placement p{{},{},2};
    for (int row:{0,1}) for (bool pm:{false,true}) {
        const std::string rail=pm?"VDD":"VSS";
        Fet f{(pm?"MP":"MN")+std::to_string(row),row==0?"Z":"Y",row==0?"A":"Z",rail,rail,pm,2};
        (pm?p.p:p.n).push_back({f,0,true,row});
    }
    const auto nets=run(1,cell,p,2);
    if (pins(nets)!=Pins{{"A",{0,108}},{"Y",{54,288}}})
        throw std::runtime_error("BUF port mismatch");
    for (const auto& net:nets) if (net.name=="Z" && net.terminals.size()==4) return;
    throw std::runtime_error("two-row BUF lost a branch contact");
}
}
int main() {
    check_nand(); check_buf();
    std::cout<<"Matched three NAND2 port choices and four internal BUF contacts.\n";
}
