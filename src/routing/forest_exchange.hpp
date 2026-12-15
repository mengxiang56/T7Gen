#pragma once
#include "routing/detail.hpp"

#include <algorithm>
#include <numeric>
#include <random>

namespace stdgen::routing_detail {

// A displacement can move the last unconnected branch to a different net.
// Keep the best complete forest outside this walk and never publish a prefix.
class ForestExchange {
    const std::vector<Job>& jobs;
    std::mt19937 rng;
    std::vector<int> failures,visits,last;
    int step=0;

public:
    std::vector<size_t> order;
    explicit ForestExchange(const std::vector<Job>& jobs,unsigned seed)
        :jobs(jobs),rng(seed),failures(jobs.size()),visits(jobs.size()),last(jobs.size()),order(jobs.size()) {
        std::iota(order.begin(),order.end(),0);
    }

    size_t choose(const std::vector<size_t>& genes) {
        ++step;
        std::shuffle(order.begin(),order.end(),rng);
        size_t target=jobs.size();
        int highest=std::numeric_limits<int>::min();
        for (auto i:order) if (!genes[i]) {
            const int priority=int(rng()%5)+std::min(10,failures[i])+int(jobs[i].contacts.size());
            if (priority>highest) {
                target=i;
                highest=priority;
            }
        }
        if (target<jobs.size()) ++visits[target];
        return target;
    }

    // Tight neighborhoods preserve prior work. Broader ones let the
    // connecting tree cross a channel blocked by more than one owner.
    bool frozen(size_t i) {
        const unsigned percent=step%4==1 ? 5 : step%4==2 ? 18 : 40;
        return (last[i] && step-last[i]<5) || rng()%100>=percent;
    }
    void charge(size_t i,const Tracks::Bits& halo,std::vector<int>& costs) const {
        const int price=18+std::min(80,visits[i]*3);
        for (size_t k=0;k<halo.size();++k)
            for (auto bits=halo[k];bits;bits&=bits-1)
                costs[k*64+__builtin_ctzll(bits)]+=price;
    }
    std::optional<NetRoute> connect(Tracks tracks,const CutRows& rows,size_t net,
                                    const Tracks::Bits& anchors,unsigned& checks) {
        for (size_t k=0;k<anchors.size();++k) tracks.blocked[k]|=anchors[k];
        std::vector<size_t> links(jobs[net].spanning_tree.size());
        std::iota(links.begin(),links.end(),0);
        std::shuffle(links.begin(),links.end(),rng);
        BranchCutCheck check{rows,int(net),n7::x(tracks.last)+n7::pitch,checks,{},0,nullptr};
        return route_job(tracks,jobs[net],links,&check);
    }
    void failed(size_t i) { --failures[i]; }
    void displaced(size_t i) { ++failures[i]; }
    void commit(size_t i) { last[i]=step; }
    void restart() {std::fill(last.begin(),last.end(),0);}
    void shuffle(std::vector<size_t>& nets) {std::shuffle(nets.begin(),nets.end(),rng);}
};
} // namespace stdgen::routing_detail
