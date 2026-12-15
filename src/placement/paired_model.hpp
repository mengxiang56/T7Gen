#pragma once
#include "tech/tsmc7/grid.hpp"
#include "tech/tsmc7/local_interconnect.hpp"
#include <map>
#include <random>

namespace stdgen::placement::paired {
using Ends=std::array<int,2>;
struct Edge {
    const Fet* fet;
    int gate;
    Ends net;
};
struct Column {
    std::array<Edge,2> devices;
    Ends end(int side) const {return {devices[0].net[side],devices[1].net[side]};}
    void reverse() {
        for (auto& edge:devices) std::swap(edge.net[0],edge.net[1]);
    }
};
using Trail=std::vector<Column>;
using Cover=std::vector<Trail>;
struct Dual {
    std::map<std::string,int> ids;
    std::array<std::vector<Edge>,2> bands;
    std::vector<std::vector<int>> adjacent;
    std::vector<bool> signal;

    explicit Dual(const Cell& cell) {
        auto id=[&](const std::string& name) {
            auto [it,fresh]=ids.emplace(name,int(ids.size()));
            if (fresh) {
                signal.push_back(!n7::rail(name));
                adjacent.emplace_back();
            }
            return it->second;
        };
        for (const auto& f:cell.devices) {
            Edge edge{&f,id(f.gate),{id(f.drain),id(f.source)}};
            bands[f.pmos].push_back(edge);
            for (int v:edge.net) adjacent[v].push_back(edge.gate);
        }
        for (auto& a:adjacent) std::sort(a.begin(),a.end());
    }
    int match(int a,int b) const {
        if (!signal[a] || !signal[b]) return signal[a]==signal[b] ? 12:0;
        if (a==b) return 20;
        const auto& u=adjacent[a];
        const auto& v=adjacent[b];
        return (u==v ? 10:0)+(u.size()==v.size() ? 3:0);
    }
    // A column is an edge on the product of the N and P diffusion graphs.
    // A join at a product vertex saves a break on both polarities at once.
    Trail pair(std::mt19937& rng) const {
        auto pool=bands;
        for (auto& band:pool) std::shuffle(band.begin(),band.end(),rng);
        Trail out;
        for (const auto& n:pool[0]) {
            int best=-1;
            size_t index=0;
            bool reverse=false;
            for (size_t j=0;j<pool[1].size();++j) {
                const auto& p=pool[1][j];
                int same= n.gate==p.gate || (n7::local_short(*n.fet) && n7::local_short(*p.fet));
                for (int f:{0,1}) {
                    int score=100*same+match(n.net[0],p.net[f])+match(n.net[1],p.net[1-f]);
                    if (score>best) {best=score;index=j;reverse=f;}
                }
            }
            Edge p=pool[1][index];
            pool[1].erase(pool[1].begin()+index);
            if (reverse) std::swap(p.net[0],p.net[1]);
            out.push_back({{n,p}});
        }
        return out;
    }
};

struct Cost {
    int width=0,breaks=0,wire=0;
    int energy(int width_weight) const {return width*width_weight+breaks*24+wire;}
};
using PairGroups=std::vector<std::array<std::vector<Edge>,2>>;
using Pool=std::multimap<int,Cover>;
using Bank=std::map<int,Pool>;

PairGroups components(const Dual&);
void couple(Trail&,const Dual&,std::mt19937&);
Cover seed_cover(Trail,int,std::mt19937&);
Cost measure(const Dual&,const Cover&,int,Placement* = nullptr,bool segmented = false);
Bank segment_bank(const Dual&,const PairGroups&,int rows,bool continuous,int steps,unsigned seed,const PlacementFeedback&,bool leaf=false,
                  const std::map<std::string,size_t>* owner=nullptr);
}
