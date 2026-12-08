#pragma once
#include "tech/tsmc7/grid.hpp"
#include <map>
#include <set>
#include <climits>

namespace stdgen::n7 {
// On a long repeated structure many gates of one net can share one M0
// track. Assign by net, not by finger. A continuous M1 spine joins all
// occupied tracks of that net; a single-track internal net needs no via.
template<class Jobs,class Evaluate>
void route_buses(const Placement& p,const Jobs& jobs,Evaluate&& evaluate) {
    if (jobs.empty()) return;
    std::vector<int> gate_bit(jobs.size(),-1);
    int count=0;
    for (size_t i=0;i<jobs.size();++i) {
        if (jobs[i].contacts.empty()) return;
        for (const auto& sites:jobs[i].contacts) {
            if (sites.empty()) return;
            if (sites.front().col%2 && sites.size()>1 && gate_bit[i]<0) gate_bit[i]=count++;
        }
    }
    if (count>8) return; // Give the general router the larger track-assignment problems.
    const int last=last_column(p);
    auto point=[](int c,int t,int z){return Point{28*c,18*t,z,c};};
    using Interval=std::pair<int,int>;
    for (int mask=0;mask<(1<<count);++mask) {
        std::vector<NetRoute> routes;
        std::vector<std::map<int,Interval>> spans(jobs.size());
        for (size_t i=0;i<jobs.size();++i) {
            const auto& job=jobs[i];
            NetRoute net{job.name,{},{},{0,0,-1},true};
            const int track=gate_bit[i]>=0 && (mask&(1<<gate_bit[i])) ? 6 : 4;
            for (const auto& sites:job.contacts) {
                auto selected=std::find_if(sites.begin(),sites.end(),[&](auto n){return n.col%2 && n.track==track;});
                auto n=selected==sites.end() ? sites.front() : *selected;
                auto& span=spans[i].try_emplace(n.track,n.col,n.col).first->second;
                span.first=std::min(span.first,n.col);span.second=std::max(span.second,n.col);
                net.terminals.push_back(point(n.col,n.track,0));
                net.edges.emplace_back(point(n.col,n.track,0),point(n.col,n.track,1));
            }
            routes.push_back(std::move(net));
        }
        auto collision=[&](size_t i,int t,int lo,int hi) {
            for (size_t j=0;j<spans.size();++j) if (i!=j && spans[j].count(t)) {
                auto [a,b]=spans[j].at(t);
                if (lo<=b+1 && a<=hi+1) return true;
            }
            return false;
        };
        std::set<int> occupied;
        bool fits=true;
        for (size_t i=0;i<jobs.size() && fits;++i) {
            int spine=-1;
            if (spans[i].size()>1 || jobs[i].external) {
                std::pair<int,int> best{INT_MAX,INT_MAX};
                for (int c=0;c<=last;c+=2) {
                    if (occupied.count(c)) continue;
                    int length=0;
                    bool free=true;
                    for (auto [t,span]:spans[i]) {
                        int lo=std::min(c,span.first),hi=std::max(c,span.second);
                        if (collision(i,t,lo,hi)) {free=false;break;}
                        length+=hi-lo;
                    }
                    auto cost=std::make_pair(length,std::abs(2*c-last));
                    if (free && cost<best) {best=cost;spine=c;}
                }
                if (spine<0) {fits=false;break;}
                occupied.insert(spine);
            }
            for (auto& [t,span]:spans[i]) {
                auto& [lo,hi]=span;
                if (spine>=0) {
                    lo=std::min(lo,spine);hi=std::max(hi,spine);
                    for (int z:{1,2}) routes[i].edges.emplace_back(point(spine,t,z),point(spine,t,z+1));
                }
                if (collision(i,t,lo,hi)) {fits=false;break;}
                for (int c=lo;c<hi;++c) routes[i].edges.emplace_back(point(c,t,1),point(c+1,t,1));
            }
            if (spine>=0) {
                int first=spans[i].begin()->first,end=spans[i].rbegin()->first;
                for (int t=first;t<end;t+=2)
                    routes[i].edges.emplace_back(point(spine,t,3),point(spine,t+2,3));
                if (jobs[i].external) routes[i].pin=point(spine,first,3);
            }
        }
        if (fits) evaluate(p,std::move(routes));
    }
}
}
