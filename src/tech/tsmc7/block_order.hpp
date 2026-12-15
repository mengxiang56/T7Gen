#pragma once
#include "tech/tsmc7/grid.hpp"
#include "tech/tsmc7/diffusion_seams.hpp"
#include <limits>
#include <map>
#include <tuple>
#include <set>

namespace stdgen::n7 {
// For a fixed set of one-row block layouts the cost of adding a block
// depends only on the placed subset, its right boundary and orientation.
// Wire span is the integral of the number of signal nets crossing each cut.
inline Placement order_blocks(const std::vector<Placement>& blocks,Placement* stitched=nullptr) {
    using Ends=std::array<std::string,2>;
    struct Variant {int w;Ends left{},right{};std::vector<std::pair<int,unsigned>> events;};
    int n=blocks.size();
    const int full=(1<<n)-1;
    std::map<std::string,int> ids;
    std::vector<unsigned> ownership;
    std::vector<Variant> variants;
    for (int i=0;i<n;++i) for (bool flip:{false,true}) {
        const auto& block=blocks[i];
        Variant v{block.width,{},{},{}};
        std::map<int,std::pair<int,int>> intervals;
        for (const auto* row:{&block.n,&block.p}) for (const auto& d:*row) {
            int x=flip ? block.width-d.x-2 : d.x;
            bool f=flip!=d.flipped;
            const std::string* terminals[]={f ? &d.fet.source : &d.fet.drain,&d.fet.gate,f ? &d.fet.drain : &d.fet.source};
            if (x==0) v.left[d.fet.pmos]=*terminals[0];
            if (x+2==v.w) v.right[d.fet.pmos]=*terminals[2];
            for(int t=0;t<3;++t) {
                const auto& name=*terminals[t];
                if (name=="VDD" || name=="VSS") continue;
                auto [it,fresh]=ids.emplace(name,ids.size());
                if (fresh) ownership.push_back(0);
                int id=it->second;ownership[id]|=1u<<i;
                auto& span=intervals.try_emplace(id,x+t,x+t).first->second;
                span.first=std::min(span.first,x+t);span.second=std::max(span.second,x+t);
            }
        }
        for (auto [id,span]:intervals) {
            v.events.emplace_back(span.first,2u*id);
            v.events.emplace_back(span.second,2u*id+1);
        }
        variants.push_back(std::move(v));
    }
    struct State {int width=100000000,wire=0,prev=-1;};
    const int m=2*n;
    std::vector<State> dp((full+1)*m);
    for (int subset=0;subset<full;++subset) {
        int crossing=0;
        for (auto mask:ownership) crossing+=bool(mask&subset) && bool(mask&~subset);
        for (int k=0;k<m;++k) {
            int add=1<<(k/2);
            if (subset&add) continue;
            const auto& v=variants[k];
            int cost=crossing*v.w;
            for (auto [x,ev]:v.events) {
                unsigned mask=ownership[ev/2];
                if (!(ev%2) && !(mask&subset)) cost+=v.w-x;
                if (ev%2 && !(mask&~(subset|add))) cost-=v.w-x;
            }
            auto& dest=dp[(subset|add)*m+k];
            if (!subset) {dest={v.w,cost,-1};continue;}
            for (int prev=0;prev<m;++prev) if (subset&(1<<(prev/2))) {
                auto old=dp[subset*m+prev];
                int gap=variants[prev].right==v.left ? 0 : 4;
                int width=old.width+gap+v.w,wire=old.wire+crossing*gap+cost;
                if (std::tie(width,wire)<std::tie(dest.width,dest.wire)) dest={width,wire,prev};
            }
        }
    }
    int end=0;
    for (int k=1;k<m;++k) {
        auto a=dp[full*m+k],b=dp[full*m+end];
        if (std::tie(a.width,a.wire)<std::tie(b.width,b.wire)) end=k;
    }
    Placement result{};
    std::vector<std::pair<int,int>> order;
    for (int subset=full;subset;) {
        auto state=dp[subset*m+end];
        order.emplace_back(end,state.width-blocks[end/2].width);
        subset^=1<<(end/2);end=state.prev;
    }
    // Preserve the DP contour. Its pairwise end cost does not see a
    // recessed band across several blocks. Re-stitch that same order using
    // the two actual exposed diffusions for the alternate contour.
    if (stitched) *stitched=Placement{};
    for (auto it=order.rbegin();it!=order.rend();++it) {
        auto [variant,offset]=*it;
        const auto& block=blocks[variant/2];
        append_block(result,block,variant%2,offset-result.width);
        if (stitched) append_block(*stitched,block,variant%2);
    }
    for (auto* layout:{&result,stitched}) if (layout)
        for (auto* row:{&layout->n,&layout->p})
            std::sort(row->begin(),row->end(),[](const Placed& a,const Placed& b){return a.x<b.x;});
    return result;
}
}
