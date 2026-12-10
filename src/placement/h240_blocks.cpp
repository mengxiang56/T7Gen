#include "placement/h240_blocks.hpp"
#include "placement/placement_internal.hpp"
#include <algorithm>
#include <map>
#include <numeric>
#include <set>
#include <tuple>

namespace stdgen::placement {
namespace {
constexpr size_t side_limit=8;
bool signal(const std::string& net) {
    return !is_supply(net) && net!="VPP" && net!="VBB";
}

class DisjointSets {
    std::vector<size_t> parent;
public:
    explicit DisjointSets(size_t n) : parent(n) { std::iota(parent.begin(),parent.end(),0); }
    size_t root(size_t i) {
        while (parent[i]!=i) {
            parent[i]=parent[parent[i]];
            i=parent[i];
        }
        return i;
    }
    void join(size_t i,size_t j) { parent[root(i)]=root(j); }
};

using FingerKey=std::tuple<bool,std::string,std::string,std::string>;
FingerKey finger_key(const Fet& f) {
    auto [a,b]=std::minmax(f.source,f.drain);
    return {f.pmos,f.gate,a,b};
}

// Pack complete parallel bundles around shared inputs and diffusion branches.
// A bundle larger than a whole band is split only at the band capacity.
void split_large(const Cell& cell,const std::vector<size_t>& group,DeviceGroups& result,size_t capacity) {
    std::map<FingerKey,std::vector<size_t>> fingers;
    for (auto i:group) fingers[finger_key(cell.devices[i])].push_back(i);
    DeviceGroups bundles;
    for (const auto& entry:fingers) {
        const auto& bundle=entry.second;
        for (size_t i=0;i<bundle.size();i+=capacity)
            bundles.emplace_back(bundle.begin()+i,bundle.begin()+std::min(i+capacity,bundle.size()));
    }
    while (!bundles.empty()) {
        auto& part=result.emplace_back();
        std::array<size_t,2> count{};
        std::set<std::string> gates,diffusions;
        for (;;) {
            auto best=bundles.end();
            std::tuple<int,int,int> best_score;
            for (auto it=bundles.begin();it!=bundles.end();++it) {
                const auto& f=cell.devices[it->front()];
                if (count[f.pmos]+it->size()>capacity) continue;
                auto score=std::make_tuple(int(gates.count(f.gate)),
                    int(diffusions.count(f.source)+diffusions.count(f.drain)),int(it->size()));
                if (best==bundles.end() || score>best_score) {best=it;best_score=score;}
            }
            if (best==bundles.end()) break;
            const auto& f=cell.devices[best->front()];
            gates.insert(f.gate);
            for (auto net:{&f.source,&f.drain}) if (signal(*net)) diffusions.insert(*net);
            count[f.pmos]+=best->size();
            part.insert(part.end(),best->begin(),best->end());
            bundles.erase(best);
        }
        std::sort(part.begin(),part.end());
    }
}
}

DeviceGroups components_for_h240(const Cell& cell,int rows) {
    DisjointSets sets(cell.devices.size());
    std::map<FingerKey,size_t> fingers;
    std::map<std::string,size_t> diffusion;
    using Inputs=std::array<std::set<std::string>,2>;
    std::map<std::string,Inputs> rail_inputs;
    auto dummy_strap=[](const Fet& f) { return f.drain==f.gate && f.source==f.gate; };
    std::set<std::string> gate_nets;
    for (const auto& f:cell.devices)
        if (signal(f.gate) && !dummy_strap(f)) gate_nets.insert(f.gate);
    for (size_t i=0;i<cell.devices.size();++i) {
        const auto& f=cell.devices[i];
        sets.join(i,fingers.emplace(finger_key(f),i).first->second);
        for (auto net:{&f.source,&f.drain}) if (signal(*net) && !gate_nets.count(*net))
            sets.join(i,diffusion.emplace(*net,i).first->second);
        const char* rail=f.pmos ? "VDD" : "VSS";
        if (signal(f.gate)) {
            if (f.source==rail && signal(f.drain)) rail_inputs[f.drain][f.pmos].insert(f.gate);
            if (f.drain==rail && signal(f.source)) rail_inputs[f.source][f.pmos].insert(f.gate);
        }
    }
    // Index the original components: a gate acquired from a later merge
    // must never become evidence for pairing another driver of the red net.
    using Boundary=std::pair<std::string,std::string>;
    // At a shared output record the data input behind each N/P switch.
    // Looking across an internal strap here describes the switch arm only;
    // it does not union devices through a gate-bearing diffusion.
    std::map<Boundary,Inputs> arms;
    struct Pins {std::set<std::string> gates,red; bool occupied=false;};
    std::map<size_t,std::array<Pins,2>> stage;
    for (size_t i=0;i<cell.devices.size();++i) {
        const auto& f=cell.devices[i];
        auto& pins=stage[sets.root(i)][f.pmos];
        pins.occupied=true;
        if (signal(f.gate)) pins.gates.insert(f.gate);
        for (auto net:{&f.drain,&f.source}) if (gate_nets.count(*net)) {
            pins.red.insert(*net);
            const auto& far=net==&f.drain ? f.source : f.drain;
            auto arm=rail_inputs.find(far);
            if (far==*net || arm==rail_inputs.end()) continue;
            const auto& inputs=arm->second[f.pmos];
            auto& data=arms[{*net,f.gate}][f.pmos];
            data.insert(inputs.begin(),inputs.end());
        }
    }
    // A select connecting N(data A) to P(data B) is ambiguous only when
    // the same output also has the reversed switch N(data B)/P(data A).
    // Pair by common data in that case, even for externally supplied clocks.
    using Arm=std::tuple<std::string,std::string,std::string>;
    std::map<Arm,std::vector<Boundary>> switches;
    for (const auto& [pin,data]:arms)
        if (data[0].size()==1 && data[1].size()==1 && data[0]!=data[1])
            switches[{pin.first,*data[0].begin(),*data[1].begin()}].push_back(pin);
    std::set<Boundary> crossed_selects;
    for (const auto& [arm,pins]:switches) {
        const auto& [net,n,p]=arm;
        if (switches.count({net,p,n})) crossed_selects.insert(pins.begin(),pins.end());
    }
    std::map<Boundary,std::array<std::vector<size_t>,2>> drivers;
    for (const auto& [root,sides]:stage) for (int s:{0,1}) {
        // A pure-D/S component containing both polarities already forms
        // its own branch (e.g. data inverter plus transmission gate).
        if (sides[1-s].occupied) continue;
        for (const auto& net:sides[s].red) for (const auto& gate:sides[s].gates)
            if (!crossed_selects.count({net,gate})) drivers[{net,gate}][s].push_back(root);
    }
    for (const auto& entry:drivers) {
        const auto& sides=entry.second;
        if (sides[0].empty() || sides[1].empty()) continue;
        for (auto n:sides[0]) sets.join(n,sides[1].front());
        for (auto p:sides[1]) sets.join(sides[0].front(),p);
    }
    DeviceGroups natural,result;
    std::map<size_t,size_t> groups;
    for (size_t i=0;i<cell.devices.size();++i) {
        auto [it,added]=groups.emplace(sets.root(i),natural.size());
        if (added) natural.emplace_back();
        natural[it->second].push_back(i);
    }
    for (auto& group:natural) {
        size_t p=std::count_if(group.begin(),group.end(),[&](auto i){return cell.devices[i].pmos;});
        if (std::max(p,group.size()-p)>side_limit) {
            size_t capacity=side_limit;
            // A homogeneous complementary finger bank can be striped evenly
            // across physical rows without cutting a series diffusion path.
            if (rows>=3 && p*2==group.size() && p%rows==0) {
                std::set<FingerKey> types;
                for (auto i:group) types.insert(finger_key(cell.devices[i]));
                if (types.size()==2) capacity=std::min(capacity,p/rows);
            }
            split_large(cell,group,result,capacity);
        }
        else result.push_back(std::move(group));
    }
    return result;
}

z3::expr crossing_terminals(const Cell& cell,const std::vector<size_t>& group_of,
                            const std::vector<z3::expr>& rows,int nrows) {
    auto& ctx=rows.front().ctx();
    const auto zero=ctx.int_val(0);
    std::map<std::string,std::map<size_t,int>> terminals;
    for (size_t i=0;i<cell.devices.size();++i) {
        const auto& f=cell.devices[i];
        for (auto net:{&f.drain,&f.source,&f.gate})
            if (signal(*net)) ++terminals[*net][group_of[i]];
    }
    auto cost=zero;
    for (const auto& entry:terminals) {
        if (entry.second.size()<2) continue;
        int total=0;
        for (auto term:entry.second) total+=term.second;
        auto maximum=zero;
        for (int r=0;r<nrows;++r) {
            auto local=zero;
            for (auto [block,count]:entry.second)
                local=local+z3::ite(rows[block]==r,ctx.int_val(count),zero);
            maximum=z3::ite(local>maximum,local,maximum);
        }
        cost=cost+total-maximum;
    }
    return cost.simplify();
}
}
