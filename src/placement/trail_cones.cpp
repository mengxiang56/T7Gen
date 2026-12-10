#include "placement/trail_cones.hpp"
#include "placement/placement_internal.hpp"

#include <algorithm>
#include <map>
#include <queue>
#include <set>

namespace stdgen::placement {
std::vector<int> repeated_port_cones(const Cell& cell) {
    // Bipartite graph. Parallel incidences retain multiplicity and D/S
    // exchange does not change an edge label. Ignore rail and body hubs.
    std::map<std::string,int> nets;
    const int count=cell.devices.size();
    using Arc=std::pair<int,int>; // terminal role, neighbor
    std::vector<std::vector<Arc>> adj(count);
    std::set<std::string> supplies;
    for (const auto& f:cell.devices) supplies.insert(f.bulk);
    for (int i=0;i<count;++i) {
        const auto& f=cell.devices[i];
        for (const auto* net:{&f.gate,&f.drain,&f.source}) {
            if (is_supply(*net) || supplies.count(*net)) continue;
            auto [it,added]=nets.emplace(*net,int(adj.size()));
            if (added) adj.emplace_back();
            const int role=net==&f.gate;
            adj[i].emplace_back(role,it->second);
            adj[it->second].emplace_back(role,i);
        }
    }
    std::vector<int> colors(adj.size(),2);
    std::vector<bool> port(adj.size());
    for (const auto& pin:cell.pins) if (nets.count(pin)) port[nets.at(pin)]=true;
    auto boundary=port;
    for (size_t i=count;i<adj.size();++i) {
        int fanout=0;
        for (auto [role,device]:adj[i]) {
            const auto& f=cell.devices[device];
            if (role && (f.source!=f.gate || f.drain!=f.gate)) ++fanout;
        }
        boundary[i]=boundary[i] || fanout>=4;
    }
    for (int i=0;i<count;++i) colors[i]=cell.devices[i].pmos;
    for (size_t i=count;i<adj.size();++i) if (port[i]) colors[i]=3;
    // Two hops distinguish the pull-up/down and gate/diffusion roles at
    // each external port without using port labels or device names.
    for (int round=0;round<2;++round) {
        std::map<std::vector<int>,int> classes;
        std::vector<std::vector<int>> neighborhoods(adj.size());
        for (size_t i=0;i<adj.size();++i) {
            auto& key=neighborhoods[i];
            key.push_back(colors[i]);
            for (auto [role,to]:adj[i]) key.push_back(2*colors[to]+role);
            std::sort(key.begin()+1,key.end());
            classes.emplace(key,0);
        }
        int next=0;
        for (auto& entry:classes) entry.second=next++;
        for (size_t i=0;i<adj.size();++i) colors[i]=classes.at(neighborhoods[i]);
    }
    std::map<int,std::vector<int>> families;
    for (const auto& name:cell.pins) if (nets.count(name)) {
        int id=nets.at(name);
        families[colors[id]].push_back(id);
    }
    std::vector<int> best(count,-1);
    int best_coverage=0;
    for (const auto& entry:families) {
        const auto& roots=entry.second;
        if (roots.size()<2) continue;
        std::vector<int> distance(adj.size(),-1),owner(adj.size(),-1);
        std::queue<int> pending;
        for (size_t i=0;i<roots.size();++i) {
            int root=roots[i];
            distance[root]=0; owner[root]=i; pending.push(root);
        }
        // Process breadth-first so every equal-distance owner is known
        // before expanding that vertex. Ties propagate as shared logic.
        while (!pending.empty()) {
            int u=pending.front(); pending.pop();
            if (distance[u] && boundary[u]) continue;
            for (auto arc:adj[u]) {
                int v=arc.second;
                if (distance[v]<0) {
                    distance[v]=distance[u]+1; owner[v]=owner[u]; pending.push(v);
                } else if (distance[v]==distance[u]+1 && owner[v]!=owner[u]) owner[v]=-1;
            }
        }
        // Attach the remaining loads of a local high-fanout state net if
        // all its labeled devices belong to the same cone. Keep shared
        // controls and external scan-chain links as boundaries.
        auto expanded=owner;
        for (int i=0;i<count;++i) if (owner[i]<0) {
            std::set<int> neighbors;
            for (auto [role,v]:adj[i]) {
                if (!role || port[v] || !boundary[v]) continue;
                for (auto arc:adj[v]) if (owner[arc.second]>=0)
                    neighbors.insert(owner[arc.second]);
            }
            if (neighbors.size()==1) expanded[i]=*neighbors.begin();
        }
        owner.swap(expanded);
        // Prefer families with substantial support in *every* copy. A
        // global control port next to a wide fanout is a poor slice root.
        std::vector<int> sizes(roots.size());
        for (int i=0;i<count;++i) if (owner[i]>=0) ++sizes[owner[i]];
        int support=*std::min_element(sizes.begin(),sizes.end());
        int coverage=support*int(roots.size());
        if (support>=3 && coverage>best_coverage) {
            best_coverage=coverage;
            best.assign(owner.begin(),owner.begin()+count);
        }
    }
    return best;
}
}
