#pragma once
#include "tech/tsmc7/grid.hpp"
#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <tuple>

namespace stdgen::n7 {
// An unbroken diffusion island is a trail of source/drain edges. Each
// connected component needs at least max(1,odd_degree_vertices/2) trails.
inline int diffusion_lower_bound(const Cell& cell) {
    int bound=0;
    for (bool pmos:{false,true}) {
        int gates=0, islands=0;
        std::map<std::string,std::vector<std::string>> graph;
        for (const auto& f:cell.devices) if (f.pmos==pmos) {
            ++gates;
            graph[f.source].push_back(f.drain);
            graph[f.drain].push_back(f.source);
        }
        std::set<std::string> seen;
        for (const auto& [start,edges]:graph) {
            if (seen.count(start)) continue;
            int odd=0;
            std::vector<std::string> stack{start};
            while (!stack.empty()) {
                auto v=stack.back();stack.pop_back();
                if (!seen.insert(v).second) continue;
                const auto& adjacent=graph.at(v);
                odd+=adjacent.size()%2;
                stack.insert(stack.end(),adjacent.begin(),adjacent.end());
            }
            islands+=std::max(1,odd/2);
        }
        bound=std::max(bound,gates+2*islands);
    }
    return pitch*bound;
}
// Pair gates with the same net, including repeated gate fingers. Unmatched
// fingers get an island in their own polarity. A shared OD needs matching
// source/drain nets in both rows, otherwise reserve two PODE columns.
inline std::vector<Placement> island_orders(const Cell& cell,bool pair_by_net=false,
                                             Config::Clock::time_point deadline=Config::Clock::time_point::max()) {
    using Pair = std::array<const Fet*,2>;
    std::map<std::string,std::array<std::vector<const Fet*>,2>> gates;
    for (const auto& f:cell.devices) gates[!pair_by_net && local_short(f) ? std::string{} : f.gate][f.pmos].push_back(&f);
    std::mt19937 rng(1);
    std::set<std::vector<int>> seen;
    std::vector<std::pair<std::pair<int,int>,Placement>> candidates;
    for (int sample=0;sample<1024 && Config::Clock::now()<deadline;++sample) {
        std::vector<Pair> pairs;
        for (auto& [name,rows]:gates) {
            for (auto& row:rows) std::shuffle(row.begin(),row.end(),rng);
            for (size_t i=0;i<std::max(rows[0].size(),rows[1].size());++i) {
                Pair pair{};
                for (int j=0;j<2;++j) if (i<rows[j].size()) pair[j]=rows[j][i];
                pairs.push_back(pair);
            }
        }
        Placement p{{},{},0};
        std::array<std::string,2> tail{};
        std::map<std::string,std::pair<int,int>> spans;
        std::vector<int> signature;
        while (!pairs.empty()) {
            std::shuffle(pairs.begin(),pairs.end(),rng);
            size_t selected=0;
            int orientation=0;
            bool shared=false;
            const int first=rng()%4;
            for (size_t i=0;i<pairs.size() && !shared;++i) {
                for (int k=0;k<4;++k) {
                    const int flips=(first+k)%4;
                    bool matches=true;
                    for (int j=0;j<2;++j) {
                        const auto f=pairs[i][j];
                        if (!f) matches &= tail[j].empty();
                        else matches &= tail[j]==((flips&(1<<j)) ? f->source : f->drain);
                    }
                    if (matches || (!i && !k)) {selected=i; orientation=flips;}
                    if (matches) {shared=true;break;}
                }
            }
            int x=p.width ? p.width+(shared ? 0 : 4) : 0;
            auto pair=pairs[selected];
            for (int j=0;j<2;++j) {
                const auto f=pair[j];
                if (!f) {tail[j].clear();signature.push_back(-1);continue;}
                bool flip=orientation&(1<<j);
                const auto& left=flip ? f->source : f->drain;
                tail[j]=flip ? f->drain : f->source;
                for (auto [net,col]:{std::make_pair(&left,x),{&f->gate,x+1},{static_cast<const std::string*>(&tail[j]),x+2}}) {
                    if (*net=="VSS" || *net=="VDD") continue;
                    auto [it,fresh]=spans.emplace(*net,std::make_pair(col,col));
                    it->second.first=std::min(it->second.first,col);
                    it->second.second=std::max(it->second.second,col);
                }
                (j ? p.p : p.n).push_back({*f,x,flip});
                signature.push_back(2*static_cast<int>(f-cell.devices.data())+int(flip && left!=tail[j]));
            }
            p.width=x+2;
            pairs.erase(pairs.begin()+selected);
        }
        if (!seen.insert(signature).second) continue;
        int length=0;
        for (const auto& entry:spans) length+=entry.second.second-entry.second.first;
        candidates.push_back({{p.width,length},std::move(p)});
    }
    std::stable_sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b){return a.first<b.first;});
    std::vector<Placement> orders;
    for (auto& entry:candidates) {
        orders.push_back(std::move(entry.second));
        if (orders.size()==(pair_by_net ? 256u : 48u)) break;
    }
    return orders;
}
}
