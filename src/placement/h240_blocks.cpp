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
void split_large(const Cell& cell,const std::vector<size_t>& group,DeviceGroups& result) {
    std::map<FingerKey,std::vector<size_t>> fingers;
    for (auto i:group) fingers[finger_key(cell.devices[i])].push_back(i);
    DeviceGroups bundles;
    for (const auto& entry:fingers) {
        const auto& bundle=entry.second;
        for (size_t i=0;i<bundle.size();i+=side_limit)
            bundles.emplace_back(bundle.begin()+i,bundle.begin()+std::min(i+side_limit,bundle.size()));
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
                if (count[f.pmos]+it->size()>side_limit) continue;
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

DeviceGroups components_for_h240(const Cell& cell) {
    DisjointSets sets(cell.devices.size());
    std::map<FingerKey,size_t> fingers;
    std::map<std::string,size_t> diffusion;
    for (size_t i=0;i<cell.devices.size();++i) {
        const auto& f=cell.devices[i];
        sets.join(i,fingers.emplace(finger_key(f),i).first->second);
        // Merge devices sharing a non-supply drain/source net (keeps pull-up
        // and pull-down of each CMOS stage together), while cutting D/S->gate
        // edges by never merging through gate terminals.
        for (auto net:{&f.source,&f.drain}) if (signal(*net))
            sets.join(i,diffusion.emplace(*net,i).first->second);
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
        if (std::max(p,group.size()-p)>side_limit) split_large(cell,group,result);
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
