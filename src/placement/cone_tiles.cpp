#include "placement/cone_tiles.hpp"
#include "placement/placement_internal.hpp"
#include "search_log.hpp"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <random>
#include <set>

namespace stdgen::placement {
namespace {
using Nets=std::set<std::string>;
struct Cone {
    Nets gate,output;
    size_t devices=0;
};
struct Components {
    std::vector<int> group;
    explicit Components(const Cell& c) : group(c.devices.size()) {
        std::iota(group.begin(),group.end(),0);
        std::map<std::string,int> driver;
        for (size_t i=0;i<c.devices.size();++i) {
            const auto& d=c.devices[i];
            for (const auto* n:{&d.source,&d.drain}) if (!is_supply(*n))
                join(group[i],group[driver.emplace(*n,i).first->second]);
        }
    }
    void join(int a,int b) {
        if (a!=b) std::replace(group.begin(),group.end(),std::max(a,b),std::min(a,b));
    }
    std::map<int,Cone> graph(const Cell& c) const {
        std::map<int,Cone> cones;
        for (size_t i=0;i<group.size();++i) {
            const auto& d=c.devices[i];
            auto& s=cones[group[i]];
            ++s.devices;
            if (!is_supply(d.gate)) s.gate.insert(d.gate);
            for (const auto* n:{&d.source,&d.drain}) if (!is_supply(*n)) s.output.insert(*n);
        }
        return cones;
    }
};

bool intersect(const Nets& x,const Nets& y,int count=1) {
    for (const auto& g:x) if (y.count(g) && --count==0) return true;
    return false;
}

std::vector<int> order_tiles(const std::vector<Cell>& tiles,int bands,unsigned seed,const PlacementFeedback& budget) {
    const int cols=int(tiles.size())/bands;
    std::map<std::string,std::vector<int>> terminals;
    for (size_t i=0;i<tiles.size();++i) for (const auto& p:tiles[i].pins) terminals[p].push_back(i);
    std::vector<int> at(tiles.size()),slot(tiles.size());
    std::iota(at.begin(),at.end(),0);
    auto cost=[&] {
        std::vector<int> width(bands);
        for (size_t i=0;i<at.size();++i) {
            slot[at[i]]=i;
            width[i/cols]+=int(tiles[at[i]].devices.size());
        }
        int total=0;
        for (const auto& [name,ids]:terminals) if (ids.size()>1) {
            int l=cols,r=0,b=bands,t=0;
            for (int i:ids) {
                const int x=slot[i]%cols,y=slot[i]/cols;
                l=std::min(l,x); r=std::max(r,x);
                b=std::min(b,y); t=std::max(t,y);
            }
            total+=10*(r-l)+3*(t-b);
        }
        return total+2*(*std::max_element(width.begin(),width.end())-*std::min_element(width.begin(),width.end()));
    };
    std::mt19937 rng(seed);
    auto best=at;
    int low=cost();
    for (int trial=0;trial<8;++trial) {
        std::shuffle(at.begin(),at.end(),rng);
        int now=cost();
        for (int k=0;k<2000;++k) {
            if (k%64==0 && (Config::Clock::now()>=budget.deadline || (budget.cancelled && budget.cancelled()))) return {};
            int a=rng()%at.size(),b=rng()%at.size();
            std::swap(at[a],at[b]);
            const int change=cost()-now;
            if (change<=0 || std::generate_canonical<double,32>(rng)<std::exp(-change/(20*std::exp(-4.0*k/2000)))) {
                now+=change;
                if (now<low) {low=now;best=at;}
            } else std::swap(at[a],at[b]);
        }
    }
    return best;
}
}

std::vector<int> diffusion_components(const Cell& cell) {
    return Components(cell).group;
}

std::vector<Cell> cone_tiles(const Cell& cell,int bands,unsigned seed,const PlacementFeedback& budget) {
    Components components(cell);
    // Keep dense, strongly coupled co-fanout components together. A single
    // shared primary input is insufficient to group distinct logic cones.
    auto cones=components.graph(cell);
    for (const auto& [i,a]:cones) for (const auto& [j,b]:cones) if (i<j && intersect(a.gate,b.gate,2))
        components.join(components.group[i],components.group[j]);
    cones=components.graph(cell);
    // Attach small output stages to the producer and local input stages
    // to their sole consumer. Keep a shared driver as its own component.
    for (const auto& [i,s]:cones) if (s.devices<=6) {
        std::vector<int> consumers,producers;
        for (const auto& [j,t]:cones) if (i!=j && t.devices>s.devices) {
            if (intersect(s.gate,t.output)) producers.push_back(j);
            if (intersect(t.gate,s.output)) consumers.push_back(j);
        }
        if (producers.size()==1 && s.gate.size()==1)
            components.join(components.group[i],components.group[producers.front()]);
        else if (consumers.size()==1)
            components.join(components.group[i],components.group[consumers.front()]);
    }
    std::map<int,size_t> ids;
    std::vector<Cell> tiles;
    std::map<std::string,std::set<size_t>> users;
    for (size_t i=0;i<cell.devices.size();++i) {
        auto [it,fresh]=ids.emplace(components.group[i],tiles.size());
        if (fresh) tiles.push_back(Cell{cell.name,{},{}});
        auto& tile=tiles[it->second];
        const auto& f=cell.devices[i];
        tile.devices.push_back(f);
        for (const auto* n:{&f.source,&f.gate,&f.drain})
            if (!is_supply(*n)) users[*n].insert(it->second);
    }
    if (tiles.size()<size_t(bands) || tiles.size()>size_t(bands*4) || tiles.size()%bands) return {};
    for (const auto& part:tiles) if (part.devices.size()>80 || part.devices.size()<12) return {};
    Nets pins(cell.pins.begin(),cell.pins.end());
    size_t crossings=0;
    for (const auto& [n,parts]:users) if (parts.size()>1 || pins.count(n)) {
        for (auto id:parts) tiles[id].pins.push_back(n);
        crossings+=parts.size()>1;
    }
    std::vector<Cell> result;
    for (int i:order_tiles(tiles,bands,seed,budget)) result.push_back(std::move(tiles[i]));
    search_log("cone-pool leaves=",result.size()," crossing=",crossings);
    return result;
}

std::optional<Placement> clone_tile(const Cell& origin,const Placement& p,const Cell& target) {
    if (origin.devices.size()!=target.devices.size() || origin.pins.size()!=target.pins.size()) return {};
    std::map<std::string,std::string> forward,reverse;
    std::map<std::string,const Fet*> devices;
    auto match=[&](const std::string& a,const std::string& b) {
        if (is_supply(a) || is_supply(b)) return a==b;
        return forward.emplace(a,b).first->second==b && reverse.emplace(b,a).first->second==a;
    };
    for (size_t i=0;i<origin.devices.size();++i) {
        const auto& a=origin.devices[i];
        const auto& b=target.devices[i];
        if (a.pmos!=b.pmos || a.fins!=b.fins || a.bulk!=b.bulk || !match(a.gate,b.gate) ||
            !match(a.drain,b.drain) || !match(a.source,b.source)) return {};
        devices.emplace(a.name,&b);
    }
    Nets pins(target.pins.begin(),target.pins.end());
    for (const auto& n:origin.pins) {
        auto it=forward.find(n);
        if (it==forward.end() || !pins.count(it->second)) return {};
    }
    auto copy=p;
    for (auto* side:{&copy.n,&copy.p}) for (auto& d:*side) d.fet=*devices.at(d.fet.name);
    if (p.route_seeds) {
        auto routes=std::make_shared<std::vector<NetRoute>>(*p.route_seeds);
        for (auto& r:*routes) {
            auto it=forward.find(r.name);
            if (it==forward.end()) return {};
            r.name=it->second;
        }
        copy.route_seeds=std::move(routes);
    }
    return copy;
}
}
