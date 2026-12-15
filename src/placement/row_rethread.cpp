#include "placement/row_compaction.hpp"
#include "placement/paired_windows.hpp"
#include "placement/layout_key.hpp"
#include "search_log.hpp"
#include <algorithm>
#include <map>
#include <set>

namespace stdgen::placement {
namespace {
using namespace paired;
using Clock=Config::Clock;

// Keep a contact on an existing row of its network whenever possible.
// The map supplies ownership only. Recover the nets from the devices.
struct Demand {
    int rows=0;
    int owner=-1;
    bool shared=false,open=false;
};
using Signals=std::map<std::string_view,Demand>;
template<class Fn> void pins(const Fet& d,Fn fn) {
    for (auto* n:{&d.drain,&d.gate,&d.source})
        if (!n7::rail(*n)) fn(*n);
}
Signals demands(const Cell& cell,const Placement& parent) {
    Signals result;
    for (size_t i=0;i<cell.instances.size();++i)
        for (auto k:cell.instances[i]) pins(cell.devices.at(k),[&](const auto& n){
            auto& net=result[n];
            if (net.owner==-1) net.owner=int(i);
            net.shared|=net.owner!=int(i);
        });
    for (auto* side:{&parent.n,&parent.p}) for (auto& d:*side)
        pins(d.fet,[&](const auto& n){result[n].rows|=1<<d.row;});
    if (parent.route_seeds) for (auto& t:*parent.route_seeds)
        if (!t.connected) result[t.name].open=true;
    return result;
}

int span(const Row& row,int l,int u) {
    int width=u-l;
    for (int i=l+1;i<u;++i) width+=2*(row[i-1].right!=row[i].left);
    return width;
}
struct Window {
    int r,l,u,outside,priority;
    int size() const {return u-l;}
};
std::vector<Window> windows(const Row& row,int r,int slots,const Signals& nets) {
    int n=int(row.size());
    std::vector<Window> items;
    for (int l=0;l<n;++l) for (int u=l+1;u<=std::min(n,l+3);++u) {
        int outside=span(row,0,l)+span(row,u,n);
        if (outside>slots) continue;
        int score=2*(span(row,0,n)-outside-(u-l));
        for (int i=l;i<u;++i) for (auto* d:row[i].device) pins(d->fet,[&](const auto& s){
            auto& net=nets.at(s);
            score+=20*net.open+2*net.shared+bool(net.rows&~(1<<r));
        });
        items.push_back({r,l,u,outside,score/(u-l)});
    }
    std::stable_sort(items.begin(),items.end(),[](auto a,auto b){return a.priority>b.priority;});
    if (items.size()>12) items.resize(12);
    return items;
}

// A shortest oriented path for each exact subset and right diffusion.
// Intermediate paths need not fit either source row. Only a complete
// reassignment has to meet both boundary conditions and the target.
struct Path {
    int width=1000000,cost=0;
    unsigned order=0;
    void relax(const Path& p) {
        if (std::tie(p.width,p.cost)<std::tie(width,cost)) *this=p;
    }
};
using Paths=std::array<Path,64>;
Paths paths(const Row& dst,const Window& cut,const Row& atoms,const Signals& nets) {
    const int count=int(atoms.size())/2;
    const auto* left=cut.l ? &dst[cut.l-1].right:nullptr;
    const auto* right=cut.u<int(dst.size()) ? &dst[cut.u].left:nullptr;
    const int origin=dst[cut.l].x();
    Paths best;
    std::array<int,12> price{};
    std::array<std::array<Path,12>,64> dp;
    for (int i=0;i<count*2;++i) {
        const auto& site=atoms[i];
        int row_cost=5*std::abs(site.row()-cut.r);
        if (site.row()!=cut.r) for (auto* d:site.device) pins(d->fet,[&](const auto& n){
            const auto& net=nets.at(n);
            row_cost+=(net.rows&(1<<cut.r) ? -1:2)*(1+int(net.shared));
            if (net.open) row_cost-=5;
        });
        int bit=1<<(i/2);
        dp[bit][i]={1+2*int(left && *left!=site.left),
                    row_cost+int(site.reversed)+std::abs(origin-site.x()),unsigned(i)};
        price[i]=row_cost+int(site.reversed);
    }
    for (int mask=1;mask<(1<<count);++mask) {
        for (int i=0;i<count*2;++i) if (mask&(1<<(i/2))) {
            auto path=dp[mask][i];
            if (path.width>=1000000) continue;
            auto closed=path;
            closed.width+=cut.outside+2*int(right && *right!=atoms[i].right);
            best[mask].relax(closed);
            for (int j=0;j<count*2;++j) if (!(mask&(1<<(j/2)))) {
                int gap=2*(atoms[i].right!=atoms[j].left);
                int cost=price[j]+std::abs(origin+path.width+gap-atoms[j].x());
                dp[mask|(1<<(j/2))][j].relax(
                    {path.width+gap+1,path.cost+cost,(path.order<<4)|unsigned(j)});
            }
        }
    }
    return best;
}
struct Work {
    int priority;
    std::vector<Window> cuts;
};

void solve(const Work& work,const std::vector<Row>& rows,int slots,const Signals& nets,
           std::multimap<int,std::vector<Row>>& pool) {
    Row atoms;
    for (auto cut:work.cuts) for (int i=cut.l;i<cut.u;++i) {
        atoms.push_back(rows[cut.r][i]);
        atoms.push_back(rows[cut.r][i]);
        atoms.back().reverse();
    }
    const unsigned all=(1u<<(atoms.size()/2))-1;
    std::vector<Paths> options;
    for (auto cut:work.cuts) options.push_back(paths(rows[cut.r],cut,atoms,nets));
    std::array<unsigned,3> chosen{};
    auto assign=[&](auto&& visit,size_t k,unsigned available,int cost)->void {
        if (k<work.cuts.size()) {
            for (unsigned take=available;take;take=(take-1)&available) {
                const auto& path=options[k][take];
                if (path.width<=slots) {
                    chosen[k]=take;
                    visit(visit,k+1,available^take,cost+path.cost+3*path.width);
                }
                if (k+1==work.cuts.size()) break;
            }
            return;
        }
        if (available || (pool.size()>=128 && cost>=pool.rbegin()->first)) return;
        auto updated=rows;
        int moved=0,changed=0;
        for (size_t index=0;index<work.cuts.size();++index) {
            auto cut=work.cuts[index];
            auto& dst=updated[cut.r];
            unsigned order=options[index][chosen[index]].order;
            Row chunk;
            for (unsigned bits=chosen[index];bits;bits&=bits-1) {
                chunk.push_back(atoms[order&15]);
                order>>=4;
            }
            std::reverse(chunk.begin(),chunk.end());
            for (size_t j=0;j<chunk.size();++j) {
                auto& site=chunk[j];
                moved+=site.row()!=cut.r;
                changed+=site.reversed || int(j)>=cut.size() || site.device!=dst[cut.l+j].device;
            }
            dst.erase(dst.begin()+cut.l,dst.begin()+cut.u);
            dst.insert(dst.begin()+cut.l,chunk.begin(),chunk.end());
        }
        if (!moved || changed<2) return;
        pool.emplace(cost,std::move(updated));
        if (pool.size()>128) pool.erase(std::prev(pool.end()));
    };
    assign(assign,0,all,-3*slots*int(work.cuts.size()));
}
}

std::vector<Placement> rethread_rows(const Cell& cell,const Placement& parent,int count,int width,
                                     size_t limit,Clock::time_point deadline) {
    auto rows=paired::extract(parent,count,width);
    if (rows.empty() || !limit || Clock::now()>=deadline) return {};
    auto nets=demands(cell,parent);
    const int slots=width/2;
    int critical=0;
    std::vector<std::vector<Window>> cuts;
    for (int r=0;r<count;++r) {
        if (span(rows[r],0,int(rows[r].size()))>slots) critical|=1<<r;
        cuts.push_back(windows(rows[r],r,slots,nets));
    }
    std::vector<Work> work;
    for (int r=0;r<count;++r) for (int s=r+1;s<count;++s)
        for (auto a:cuts[r]) for (auto b:cuts[s]) {
            int pair=(1<<r)|(1<<s);
            auto rank=a.priority+b.priority-std::abs(rows[r][a.l].x()-rows[s][b.l].x())-2*(s-r);
            if (!(critical&~pair)) work.push_back({rank,{a,b}});
            if (a.size()+b.size()>5) continue;
            for (int t=s+1;t<count;++t) if (!(critical&~(pair|(1<<t)))) for (auto c:cuts[t])
                if (a.size()+b.size()+c.size()<=6)
                    work.push_back({rank+c.priority/2-std::abs(rows[t][c.l].x()-rows[s][b.l].x())-2*(t-s),{a,b,c}});
        }
    const size_t cap=std::min<size_t>(work.size(),160);
    std::partial_sort(work.begin(),work.begin()+cap,work.end(),[](auto& a,auto& b){return a.priority>b.priority;});
    std::multimap<int,std::vector<Row>> pool;
    size_t trials=0;
    for (;trials<cap && Clock::now()<deadline;++trials)
        solve(work[trials],rows,slots,nets,pool);
    std::vector<Placement> result;
    std::set<LayoutKey> seen;
    for (auto& entry:pool) {
        if (Clock::now()>=deadline) break;
        auto p=paired::pack(parent,entry.second,width);
        if (!p || !seen.insert(layout_key(*p)).second) continue;
        result.push_back(std::move(*p));
        if (result.size()==limit) break;
    }
    search_log("rethread cpp=",slots+2," critical=",critical," trials=",trials,
               " plans=",pool.size()," printable=",result.size());
    return result;
}
}
