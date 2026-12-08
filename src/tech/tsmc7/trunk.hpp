#pragma once
#include "tech/tsmc7/access.hpp"
#include "tech/tsmc7/cuts.hpp"
#include <cstdint>
#include <optional>
#include <numeric>
#include <set>

namespace stdgen::n7 {
// Each signal chooses an M1 column and horizontal M0 branches to reachable
// terminals. An internal signal confined to one M0 track needs no M1.
// Choose contact sites, compatible tracks and trunks jointly across nets.
struct TrunkPattern {
    int spine=-1, length=0;
    std::array<uint64_t,4> metal{};
    std::vector<std::pair<int,int>> terminals;
    unsigned need_n=0,need_p=0,block_n=0,block_p=0;
};

inline NetRoute draw_trunk(const std::string& name,bool port,const TrunkPattern& p) {
    NetRoute r{name,{},{},{0,0,-1},true};
    auto pt=[](int col,int track,int z){return Point{col*28,track*18,z,col};};
    for (auto [c,t]:p.terminals) {
        r.terminals.push_back(pt(c,t,0));
        r.edges.emplace_back(pt(c,t,0),pt(c,t,1));
    }
    int first=10,last=0;
    for (int i=0;i<4;++i) {
        auto bits=p.metal[i];
        if (!bits) continue;
        int t=2*i+2;
        int a=__builtin_ctzll(bits),b=63-__builtin_clzll(bits);
        for (int c=a;c<b;++c) r.edges.emplace_back(pt(c,t,1),pt(c+1,t,1));
        if (p.spine>=0) {
            for (int z=1;z<3;++z) r.edges.emplace_back(pt(p.spine,t,z),pt(p.spine,t,z+1));
            first=std::min(first,t);last=t;
        }
    }
    for (int t=first;t<last;t+=2) r.edges.emplace_back(pt(p.spine,t,3),pt(p.spine,t+2,3));
    if (port) r.pin=pt(p.spine,first,3);
    return r;
}

template<class Jobs>
std::optional<std::vector<NetRoute>> route_trunks(const Placement& order,const Jobs& jobs) {
    int last=last_column(order);
    if (last>30 || jobs.empty() || jobs.size()>10) return {};
    using Catalogue=std::vector<TrunkPattern>;
    std::vector<Catalogue> catalog(jobs.size());
    for (size_t j=0;j<jobs.size();++j) {
        const auto& job=jobs[j];
        auto& choices=catalog[j];
        std::vector<std::pair<int,int>> selected;
        auto generate=[&](auto&& self,size_t group)->void {
            if (choices.size()>=8192) return;
            if (group<job.contacts.size()) {
                for (auto n:job.contacts[group]) {
                    selected.emplace_back(n.col,n.track);
                    self(self,group+1);
                    selected.pop_back();
                }
                return;
            }
            if (selected.empty()) return;
            for (int spine=-2;spine<=last;spine+=2) {
                TrunkPattern p;
                p.spine=spine;p.terminals=selected;
                int tracks=0;
                for (auto [c,t]:selected) {
                    int a=spine<0 ? c : std::min(c,spine),b=spine<0 ? c : std::max(c,spine);
                    auto& bits=p.metal[t/2-1];
                    bits|=((uint64_t(2)<<(b-a))-1)<<a;
                    if (t==4 || t==6) {
                        unsigned bit=1u<<(c/2);
                        if (c%2) (t==4 ? p.block_n : p.block_p)|=bit|(bit<<1);
                        else (t==4 ? p.need_n : p.need_p)|=bit;
                    }
                }
                for (auto& bits:p.metal) if (bits) {
                    int a=__builtin_ctzll(bits),b=63-__builtin_clzll(bits);
                    bits=((uint64_t(2)<<(b-a))-1)<<a;
                    p.length+=b-a;++tracks;
                }
                if (spine<0 && (job.external || tracks!=1)) continue;
                if (spine>=0 && !job.external && tracks==1) continue;
                if ((p.need_n&p.block_n) || (p.need_p&p.block_p)) continue;
                p.length+=tracks*2;
                choices.push_back(std::move(p));
            }
        };
        generate(generate,0);
        if (choices.empty()) return {};
        std::stable_sort(choices.begin(),choices.end(),[](const auto& a,const auto& b){return a.length<b.length;});
    }
    std::vector<int> sequence(jobs.size());
    std::iota(sequence.begin(),sequence.end(),0);
    std::stable_sort(sequence.begin(),sequence.end(),[&](int a,int b){return catalog[a].size()<catalog[b].size();});
    std::vector<const TrunkPattern*> selected(jobs.size());
    std::vector<NetRoute> result;
    int examined=0;
    auto choose=[&](auto&& self,size_t depth,const TrunkPattern& used,unsigned trunks)->bool {
        if (depth==sequence.size()) {
            result.clear();
            for (size_t j=0;j<jobs.size();++j) result.push_back(draw_trunk(jobs[j].name,jobs[j].external,*selected[j]));
            std::vector<const NetRoute*> owners;
            for (const auto& net:result) owners.push_back(&net);
            return contact_window(owners,last,order.md_bridge).conflicts==0 &&
                   plan_cuts(owners,width(order),true).violations==0;
        }
        int j=sequence[depth];
        for (const auto& p:catalog[j]) {
            if (++examined>120000) return false;
            unsigned col=p.spine<0 ? 0 : 1u<<(p.spine/2);
            if (trunks&col) continue;
            TrunkPattern next=used;
            next.need_p|=p.need_p;next.need_n|=p.need_n;
            next.block_p|=p.block_p;next.block_n|=p.block_n;
            unsigned bridge=order.md_bridge<0 ? 0 : 1u<<(order.md_bridge/2);
            if ((next.need_p&next.block_p) || (next.need_n&next.block_n) ||
                (next.need_p&next.need_n&~bridge) || ((next.block_n|next.block_p)&bridge)) continue;
            bool overlap=false;
            for (int i=0;i<4;++i) {
                auto m=p.metal[i];
                if (m&used.metal[i]) {overlap=true;break;}
                next.metal[i]|=m|(m<<1)|(m>>1);
            }
            if (overlap) continue;
            selected[j]=&p;
            if (self(self,depth+1,next,trunks|col)) return true;
        }
        return false;
    };
    if (choose(choose,0,TrunkPattern{},0)) return result;
    return {};
}
}
