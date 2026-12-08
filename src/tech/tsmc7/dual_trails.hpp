#pragma once
#include "tech/tsmc7/islands.hpp"
#include <numeric>
#include <cmath>

namespace stdgen::n7 {
// Match diffusion graphs by their gate-labelled neighborhoods. An identical
// trail in the two graphs shares every diffusion and aligns every signal gate.
inline std::vector<Placement> dual_trails(const Cell& cell) {
    using Edge=std::tuple<int,int,std::string>;
    std::map<std::string,int> ids[2];
    std::array<std::vector<const Fet*>,2> row;
    for (const auto& f:cell.devices) {
        row[f.pmos].push_back(&f);
        auto& vertices=ids[f.pmos];
        for (const auto* name:{&f.drain,&f.source}) vertices.emplace(*name,vertices.size());
    }
    if (ids[0].size()!=ids[1].size() || row[0].size()!=row[1].size() || row[0].empty()) return {};
    const int nv=ids[0].size(),ne=row[0].size();
    auto gate=[](const Fet& f){return local_short(f) && (f.gate=="VDD" || f.gate=="VSS") ? std::string{} : f.gate;};
    using Links=std::vector<std::vector<std::pair<std::string,int>>>;
    std::array<Links,2> links{Links(nv),Links(nv)};
    std::vector<int> color[2];
    for (int r:{0,1}) {
        color[r].resize(nv);
        for (auto f:row[r]) {
            int a=ids[r].at(f->source),b=ids[r].at(f->drain);
            links[r][a].emplace_back(gate(*f),b);
            links[r][b].emplace_back(gate(*f),a);
        }
        for (const auto& [name,id]:ids[r])
            color[r][id]=name==(r ? "VDD" : "VSS") ? 1 : 0;
    }
    for (int iter=0;iter<nv;++iter) {
        using Signature=std::pair<int,std::vector<std::pair<std::string,int>>>;
        std::map<Signature,int> classes;
        std::vector<int> next[2];
        for (int r:{0,1}) for (int i=0;i<nv;++i) {
            Signature sig{color[r][i],{}};
            for (const auto& [g,j]:links[r][i]) sig.second.emplace_back(g,color[r][j]);
            std::sort(sig.second.begin(),sig.second.end());
            next[r].push_back(classes.emplace(sig,classes.size()).first->second);
        }
        if (next[0]==color[0] && next[1]==color[1]) break;
        for (int r:{0,1}) color[r]=std::move(next[r]);
    }
    std::map<int,int> corresponding;
    for (int i=0;i<nv;++i) if (!corresponding.emplace(color[1][i],i).second) return {};
    std::vector<int> mapped(nv);
    for (int i=0;i<nv;++i) {
        auto it=corresponding.find(color[0][i]);
        if (it==corresponding.end()) return {};
        mapped[i]=it->second;
        corresponding.erase(it);
    }
    auto key=[](int a,int b,const std::string& g){return Edge{std::min(a,b),std::max(a,b),g};};
    std::map<Edge,std::vector<const Fet*>> available;
    for (auto f:row[1]) available[key(ids[1].at(f->source),ids[1].at(f->drain),gate(*f))].push_back(f);
    struct Pair {int a,b;const Fet *n,*p;bool same;};
    std::vector<Pair> pairs;
    // Add a virtual vertex with one edge per odd vertex. Removing it from
    // an Euler tour gives the minimum number of continuous diffusion trails.
    std::vector<std::vector<int>> adj(nv+1);
    auto append=[&](Pair p) {
        adj[p.a].push_back(pairs.size());
        adj[p.b].push_back(pairs.size());
        pairs.push_back(p);
    };
    for (auto n:row[0]) {
        int a=ids[0].at(n->source),b=ids[0].at(n->drain);
        auto& options=available[key(mapped[a],mapped[b],gate(*n))];
        if (options.empty()) return {};
        auto p=options.back();options.pop_back();
        append({a,b,n,p,mapped[a]==ids[1].at(p->source)});
    }
    for (int i=0;i<nv;++i) if (adj[i].size()%2) append({nv,i,nullptr,nullptr,false});
    const int start=adj[nv].empty() ? 0 : nv;
    std::map<std::string,int> signal_ids;
    std::vector<std::array<int,5>> signals;
    for (const auto& p:pairs) if (p.n) {
        std::array<int,5> terms;
        int k=0;
        for (const auto* name:{&p.n->gate,&p.n->source,&p.n->drain,&p.p->source,&p.p->drain})
            terms[k++]=(*name=="VDD" || *name=="VSS") ? -1 : signal_ids.emplace(*name,signal_ids.size()).first->second;
        signals.push_back(terms);
    }
    using Step=std::pair<int,int>; // entered vertex, incoming edge
    using Order=std::vector<Step>;
    std::set<std::pair<int,Order>> best;
    std::mt19937 random(1);
    for (int iter=0;iter<192;++iter) {
        for (auto& edges:adj) std::shuffle(edges.begin(),edges.end(),random);
        std::vector<bool> used(pairs.size());
        std::vector<size_t> pos(nv+1);
        Order walk{{start,-1}},tour;
        while (!walk.empty()) {
            int v=walk.back().first;
            auto& i=pos[v];
            while (i<adj[v].size() && used[adj[v][i]]) ++i;
            if (i==adj[v].size()) {tour.push_back(walk.back());walk.pop_back();continue;}
            int e=adj[v][i++];used[e]=true;
            walk.emplace_back(pairs[e].a+pairs[e].b-v,e);
        }
        if (tour.size()!=pairs.size()+1) return {};
        std::reverse(tour.begin(),tour.end());
        int previous=100000000,local_cost=100000000;
        Order local_best;
        for (int attempt=0;attempt<10000;++attempt) {
            Order before=tour;
            // Reverse a closed subwalk. It has the same endpoints and still
            // covers precisely the same edges, but changes wire congestion.
            if (attempt) {
                int a=random()%tour.size(),b=random()%tour.size();
                if (a>b) std::swap(a,b);
                if (tour[a].first!=tour[b].first || b-a<2) continue;
                for (int i=a,j=b-1;i<j;++i,--j) std::swap(tour[i+1].second,tour[j+1].second);
                for (int i=a+1,j=b-1;i<j;++i,--j) std::swap(tour[i].first,tour[j].first);
            }
            int col=0,prev_split=-8;
            bool gap=false,ok=true;
            std::vector<int> lo(signal_ids.size(),4*ne),hi(signal_ids.size(),-1);
            for (auto [v,e]:tour) {
                if (e<0) continue;
                if (e>=ne) {gap=true;continue;}
                if (gap && col) col+=4;
                gap=false;
                const auto& p=pairs[e];
                if (p.n->gate!=p.p->gate) {
                    if (col-prev_split<8) {ok=false;break;}
                    prev_split=col;
                }
                int ns=v==p.b ? 0 : 2,ps=p.same ? ns : 2-ns;
                int off[]={1,ns,2-ns,ps,2-ps};
                for (int k=0;k<5;++k) if (int n=signals[e][k];n>=0) {
                    lo[n]=std::min(lo[n],col+off[k]);hi[n]=std::max(hi[n],col+off[k]);
                }
                col+=2;
            }
            if (!ok) {if (previous!=100000000) tour=std::move(before);continue;}
            std::vector<int> delta(col+2);
            for (size_t i=0;i<lo.size();++i) {++delta[lo[i]];--delta[hi[i]];}
            int density=0,cost=0;
            for (int d:delta) {density+=d;cost+=density*density+24*std::max(0,density-5)*std::max(0,density-5);}
            if (cost<local_cost) {local_cost=cost;local_best=tour;}
            double temperature=50.0*(10000-attempt)/10000+0.1;
            if (cost<=previous || std::generate_canonical<double,24>(random)<std::exp((previous-cost)/temperature)) previous=cost;
            else tour=std::move(before);
        }
        if (!local_best.empty()) best.emplace(local_cost,std::move(local_best));
    }
    std::vector<Placement> out;
    for (const auto& [cost,tour]:best) {
        Placement placement{};
        bool gap=false;
        for (auto [v,e]:tour) {
            if (e<0) continue;
            if (e>=ne) {gap=true;continue;}
            if (gap && placement.width) placement.width+=4;
            gap=false;
            const auto& p=pairs[e];
            placement.n.push_back({*p.n,placement.width,v==p.b});
            placement.p.push_back({*p.p,placement.width,(v==p.b)==p.same});
            placement.width+=2;
        }
        out.push_back(std::move(placement));
    }
    return out;
}
}
