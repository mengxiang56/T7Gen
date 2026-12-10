#include "routing/single_row_contacts.hpp"
#include "tech/tsmc7/access.hpp"
#include "tech/tsmc7/layout.hpp"
#include <algorithm>

namespace stdgen::routing_detail {
std::vector<Placement> contact_variants(const Placement& order) {
    auto low=row_columns(order.n),high=row_columns(order.p);
    std::vector<Placement> variants;
    Placement base=order;
    base.flexible_contacts=true;
    base.plan_contacts=true;
    base.gate_strap_access=true;
    for (int c=2;c<order.width;c+=2) {
        if (low.count(c) && high.count(c) && low.at(c)!=high.at(c)) continue;
        for (int nc:{c-2,c,c+2}) for (int pc:{c-2,c,c+2}) {
            if (low.count(c)!=(nc==c) || high.count(c)!=(pc==c)) continue;
            if (!low.count(nc) || !high.count(pc)) continue;
            const auto& net=low.at(nc);
            if (net=="VSS" || net=="VDD" || net!=high.at(pc)) continue;
            if (nc!=c && high.count((nc+c)/2) && high.at((nc+c)/2)!=net) continue;
            if (pc!=c && low.count((pc+c)/2) && low.at((pc+c)/2)!=net) continue;
            auto joined=base;
            joined.md_bridge=c;
            joined.bridge_source_n=nc;
            joined.bridge_source_p=pc;
            variants.push_back(std::move(joined));
        }
    }
    std::array<std::vector<int>,2> gaps;
    for (int top=0;top<2;++top) {
        const auto& row=top ? high : low;
        for (int c=2;c<order.width;c+=2)
            if (!row.count(c) && row.count(c-2) && row.count(c+2) &&
                row.at(c-2)==row.at(c+2) &&
                row.at(c-2)!="VDD" && row.at(c-2)!="VSS") gaps[top].push_back(c);
        gaps[top].push_back(-1);
    }
    for (int n:gaps[0]) for (int p:gaps[1]) {
        auto joined=base;
        joined.gap_strap={n,p};
        variants.push_back(std::move(joined));
    }
    return variants;
}

void single_row_contacts(const std::vector<Job>& jobs,const Placement& p,
        const std::function<bool(const std::vector<Job>&)>& visit,unsigned quota) {
    struct Group {size_t job,index;};
    std::vector<Group> groups;
    for (size_t j=0;j<jobs.size();++j)
        for (size_t i=0;i<jobs[j].contacts.size();++i) groups.push_back({j,i});
    std::stable_sort(groups.begin(),groups.end(),[&](auto a,auto b){
        return jobs[a.job].contacts[a.index].size()<jobs[b.job].contacts[b.index].size();
    });
    std::vector<Job> fixed=jobs;
    std::vector<NetRoute> partial;
    for (const auto& job:jobs) partial.push_back({job.name,{},{},{0,0,-1},true});
    std::vector<const NetRoute*> owners;
    for (const auto& n:partial) owners.push_back(&n);
    std::array<std::vector<int>,4> pads;
    for (auto& track:pads) track.resize(n7::last_column(p)+3,-1);
    unsigned nodes=0,emitted=0;
    auto walk=[&](auto&& self,size_t depth)->bool {
        if (++nodes>200*quota || emitted>=quota) return true;
        if (depth==groups.size()) {
            if (!n7::contacts_clear(p,partial) || n7::plan_cuts(owners,n7::width(p),true).violations)
                return false;
            ++emitted;

            return visit(fixed);
        }
        auto [j,i]=groups[depth];
        auto& net=partial[j];
        for (Node n:jobs[j].contacts[i]) {
            int t=n.track/2-1,at=n.col+1;
            bool blocked=false;
            for (int x=at-1;x<=at+1;++x)
                blocked|=pads[t][x]>=0 && pads[t][x]!=int(j);
            if (blocked) continue;
            int prior=pads[t][at];
            pads[t][at]=j;
            Point pt{28*n.col,18*n.track,0,n.col};
            net.terminals.push_back(pt);
            auto pad=pt;pad.z=1;
            net.edges.emplace_back(pt,pad);
            fixed[j].contacts[i]={n};
            if (!n7::contact_window(owners,n7::last_column(p),p.md_bridge).conflicts && self(self,depth+1))
                return true;
            net.edges.pop_back();
            net.terminals.pop_back();
            pads[t][at]=prior;
        }
        return false;
    };
    walk(walk,0);
}
}
