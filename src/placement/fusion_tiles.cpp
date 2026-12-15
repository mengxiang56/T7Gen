#include "placement/cone_tiles.hpp"
#include "placement/placement_internal.hpp"
#include "placement/tile_frontier.hpp"
#include "search_log.hpp"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <random>
#include <set>

namespace stdgen::placement {
namespace {
struct Signal {
    std::vector<int> owners;
    // A shared input has no driver here. Preserve its physical span but
    // don't let it pull unrelated consumers into a single logic cone.
    int driver=-1;
};
struct Instance {
    int n=0,p=0;
    int size() const {return n+p;}
};
struct Span {
    int low,high=-1;
    void add(int x) {low=std::min(x,low);high=std::max(x,high);}
    int length() const {return high-low;}
};

// Lift the instance assignment to diffusion components. Only reopen an
// instance boundary if the pressure saved compensates for new interfaces.
bool redistribute(Cell& grouped,std::vector<int>& best,int columns,int bands,
                  std::mt19937& random,const PlacementFeedback& budget) {
    const auto components=diffusion_components(grouped);
    std::vector<std::vector<size_t>> fragments;
    std::vector<int> slots,owner;
    std::map<int,int> ids;
    for (size_t i=0;i<best.size();++i) for (auto d:grouped.instances[i]) {
        auto [it,added]=ids.emplace(components[d],int(slots.size()));
        if (added) {
            slots.push_back(best[i]);
            owner.push_back(i);
            fragments.emplace_back();
        }
        if (owner[it->second]!=int(i)) return false;
        fragments[it->second].push_back(d);
    }
    if (slots.size()==best.size()) return false;
    std::map<std::string,int> signals;
    std::vector<std::vector<int>> edges;
    std::vector<Instance> counts(fragments.size());
    for (size_t j=0;j<fragments.size();++j) for (auto id:fragments[j]) {
        const auto& dev=grouped.devices[id];
        ++(dev.pmos ? counts[j].p:counts[j].n);
        for (auto* net:{&dev.gate,&dev.drain,&dev.source}) if (!is_supply(*net)) {
            auto [it,new_net]=signals.emplace(*net,int(edges.size()));
            if (new_net) edges.emplace_back();
            auto& e=edges[it->second];
            if (e.empty() || e.back()!=int(j)) e.push_back(j);
        }
    }
    std::vector<Instance> load(bands*columns);
    std::vector<int> width(columns),anchors(best.size());
    int crossings=0;
    auto score=[&] {
        crossings=0;
        std::fill(load.begin(),load.end(),Instance{});
        std::fill(width.begin(),width.end(),0);
        std::fill(anchors.begin(),anchors.end(),-1);
        int cost=0;
        for (size_t j=0;j<slots.size();++j) {
            auto& l=load[slots[j]];
            l.n+=counts[j].n;
            l.p+=counts[j].p;
            int& a=anchors[owner[j]];
            if (a<0) a=slots[j];
            else if (a!=slots[j]) cost+=12;
        }
        for (int i=0;i<bands*columns;++i) {
            int size=load[i].size();
            if (size<12 || size>80) return 1000000;
            int span=2*std::max(load[i].n,load[i].p);
            cost+=span*span/4;
            width[i%columns]=std::max(width[i%columns],span);
        }
        for (int m:width) cost+=14*m;
        for (const auto& e:edges) if (e.size()>1) {
            Span x{columns},y{bands};
            for (int i:e) {x.add(slots[i]%columns);y.add(slots[i]/columns);}
            if (x.length()+y.length()) {
                ++crossings;
                cost+=30+18*x.length()+12*y.length();
            }
        }
        return cost;
    };
    int now=score(),initial=now,low=now;
    const int allowed=crossings+1;
    if (initial>=1000000) return false;
    auto chosen=slots;
    for (int step=0;step<3500;++step) {
        if (step%64==0 && tiles::stopped(budget)) return false;
        size_t i=random()%slots.size(),j=random()%slots.size();
        int a=slots[i],b=slots[j];
        if (random()%2) std::swap(slots[i],slots[j]);
        else slots[i]=random()%(columns*bands);
        int next=score();
        if (next<low && crossings<=allowed) {low=next;chosen=slots;}
        double temperature=30*std::exp(-4.*step/3500);
        if (next<=now || std::generate_canonical<double,32>(random)<std::exp((now-next)/temperature)) now=next;
        else {slots[i]=a;slots[j]=b;}
    }
    if (initial-low<24) return false;
    search_log("fusion-rebalance fragments=",slots.size()," saved=",initial-low);
    grouped.instances=std::move(fragments);
    best=std::move(chosen);
    return true;
}
}

// Partition the source hypergraph directly onto a grid of two-row leaves.
// Instance boundaries disappear after the seed. The local placer is free to
// interleave devices, share diffusion, or split the group across both rows.
std::vector<Cell> fusion_tiles(const Cell& cell,int bands,unsigned seed,const PlacementFeedback& budget) {
    if (bands<1 || cell.instances.size()<2 || tiles::stopped(budget)) return {};
    const int total=int(cell.devices.size());
    const int count=int(cell.instances.size());
    if (total>bands*4*80) return {};
    std::map<std::string,Signal> signals;
    std::vector<Instance> instances(count);
    for (int i=0;i<count;++i) {
        for (auto index:cell.instances[i]) {
            const auto& d=cell.devices.at(index);
            ++(d.pmos ? instances[i].p:instances[i].n);
            for (const auto* net:{&d.gate,&d.source,&d.drain}) {
                if (is_supply(*net)) continue;
                auto& signal=signals[*net];
                if (signal.owners.empty() || signal.owners.back()!=i) signal.owners.push_back(i);
                if (net==&d.gate) continue;
                if (signal.driver==-1) signal.driver=i;
                else if (signal.driver!=i) signal.driver=-2;
            }
        }
    }
    std::vector<const Signal*> edges;
    const std::set<std::string> ports(cell.pins.begin(),cell.pins.end());
    int terminals=0;
    for (const auto& [net,s]:signals) {
        if (s.owners.size()>1) edges.push_back(&s);
        if (s.owners.size()>1 || ports.count(net)) terminals+=int(s.owners.size());
    }
    // Count local port incidences as well as transistors. A small but
    // input-dense cone can exhaust the two-row contact capacity first.
    const int demand=std::max((total+47)/48,(terminals+13)/14);
    // A leaf containing only small instances needs at least two. Avoid
    // annealing an impossible grid when the last band has no partner.
    const int small=int(std::count_if(instances.begin(),instances.end(),[](const auto& a){return a.size()<12;}));
    const int columns=std::min({4,(count-(small+1)/2)/bands,total/(12*bands),(demand+bands-1)/bands});
    const int leaves=columns*bands;
    if (columns<1 || leaves<2 || total>80*leaves) return {};
    std::vector<int> slots(count),best;
    std::vector<Instance> load(leaves);
    std::vector<int> rows(bands),widths(columns);
    std::vector<int> cuts(bands+columns);
    auto evaluate=[&] {
        std::fill(load.begin(),load.end(),Instance{});
        std::fill(rows.begin(),rows.end(),0);
        std::fill(widths.begin(),widths.end(),0);
        std::fill(cuts.begin(),cuts.end(),0);
        for (int i=0;i<count;++i) {
            auto& leaf=load[slots[i]];
            leaf.n+=instances[i].n;
            leaf.p+=instances[i].p;
        }
        int cost=0;
        for (int i=0;i<leaves;++i) {
            const auto& leaf=load[i];
            const int size=leaf.size();
            cost+=1000*(std::max(0,12-size)+std::max(0,size-80));
            cost+=10*std::abs(leaf.n-leaf.p);
            const int imbalance=size-total/leaves;
            cost+=imbalance*imbalance/8;
            rows[i/columns]+=size;
            widths[i%columns]=std::max(widths[i%columns],size);
        }
        for (int n:rows) cost+=2*std::abs(n-total/bands);
        cost+=3*std::accumulate(widths.begin(),widths.end(),0);
        for (const auto* s:edges) {
            Span x{columns},y{bands};
            for (int i:s->owners) {
                x.add(slots[i]%columns);
                y.add(slots[i]/columns);
            }
            const int length=x.length()+y.length();
            if (!length) continue;
            const bool local=s->driver>=0 && s->owners.size()==2;
            cost+=12*x.length()+8*y.length()+(local ? 58:12);
            if (s->driver>=0 && !local) {
                const int column=slots[s->driver]%columns,band=slots[s->driver]/columns;
                cost+=4*(std::abs(2*column-x.low-x.high)+std::abs(2*band-y.low-y.high));
            }
            for (int i=x.low;i<x.high;++i) ++cuts[i];
            for (int i=y.low;i<y.high;++i) ++cuts[columns+i];
        }
        for (int n:cuts) cost+=2*n*n;
        return cost;
    };
    std::mt19937 random(seed);
    int minimum=std::numeric_limits<int>::max();
    for (int restart=0;restart<6;++restart) {
        for (int i=0;i<count;++i) slots[i]=i%leaves;
        std::shuffle(slots.begin(),slots.end(),random);
        int current=evaluate();
        for (int step=0;step<2500;++step) {
            if (step%64==0 && tiles::stopped(budget)) return {};
            int i=random()%count,j=random()%count;
            int a=slots[i],b=slots[j];
            if (random()%2) std::swap(slots[i],slots[j]);
            else slots[i]=random()%leaves;
            int next=evaluate();
            if (next<minimum) {best=slots;minimum=next;}
            double temperature=90*std::exp(-5.*step/2500);
            if (next<=current || std::generate_canonical<double,32>(random)<std::exp((current-next)/temperature))
                current=next;
            else {slots[i]=a;slots[j]=b;}
        }
    }
    if (best.empty()) return {};
    auto grouped=cell;
    if (redistribute(grouped,best,columns,bands,random,budget)) {
        for (auto& entry:signals) entry.second.owners.clear();
        for (size_t i=0;i<best.size();++i) for (auto id:grouped.instances[i]) {
            const auto& dev=cell.devices[id];
            for (auto* net:{&dev.gate,&dev.drain,&dev.source}) if (!is_supply(*net))
                signals.at(*net).owners.push_back(i);
        }
    }
    std::vector<Cell> result(leaves);
    for (auto& part:result) part.name=cell.name;
    for (size_t i=0;i<best.size();++i) for (auto d:grouped.instances[i])
        result[best[i]].devices.push_back(cell.devices[d]);
    for (const auto& part:result) if (part.devices.size()<12 || part.devices.size()>80) return {};
    int crossing=0;
    for (const auto& [name,s]:signals) {
        std::set<int> users;
        for (int i:s.owners) users.insert(best[i]);
        if (users.size()==1 && !ports.count(name)) continue;
        for (int i:users) result[i].pins.push_back(name);
        crossing+=users.size()>1;
    }
    search_log("fusion-tiles instances=",count," leaves=",leaves," columns=",columns," crossing=",crossing);
    return result;
}
} // namespace stdgen::placement
