#include "placement/paired_model.hpp"
#include <cmath>
#include <numeric>
#include <set>

namespace stdgen::placement::paired {
namespace {
// Complete components are searched on the graph of *rail* terminals. An
// individual DFS step consumes one edge from each polarity of the same gate.
using Menus=std::vector<std::vector<Trail>>;
Menus menus(const PairGroups& groups,const Dual& graph,std::mt19937& rng,const PlacementFeedback& budget,bool leaf) {
    Menus out;
    for (auto g:groups) {
        if (Config::Clock::now()>=budget.deadline || (budget.cancelled && budget.cancelled())) return {};
        auto& options=out.emplace_back();
        std::set<std::vector<int>> profiles;
        for (auto& b:g) std::shuffle(b.begin(),b.end(),rng);
        std::array<std::vector<bool>,2> marked;
        for (auto& marks:marked) marks.resize(g[0].size());
        size_t limit=10000;
        int allowance=0;
        bool anchor=true;
        Trail prefix;
        auto enumerate=[&](auto&& self,int gaps)->void {
            if (!limit || options.size()>=96) return;
            --limit;
            if (prefix.size()==g[0].size()) {
                std::vector<int> key;
                for (auto& c:prefix) {
                    auto [n,p]=c.end(0);
                    key.insert(key.end(),{n,p,c.devices[0].gate});
                }
                auto end=prefix.back().end(1);
                key.insert(key.end(),end.begin(),end.end());
                if (profiles.insert(key).second) options.push_back(prefix);
                return;
            }
            std::set<std::array<int,5>> seen;
            for (size_t i=0;i<g[0].size();++i) if (!marked[0][i])
                for (size_t j=0;j<g[1].size();++j) if (!marked[1][j]) {
                    auto a=g[0][i],b=g[1][j];
                    if (a.gate!=b.gate && !(n7::local_short(*a.fet) && n7::local_short(*b.fet))) continue;
                    for (int f:{0,1,2,3}) {
                        if (!limit || options.size()>=96) return;
                        Column c{{a,b}};
                        for (int k:{0,1}) if (f&(1<<k)) std::swap(c.devices[k].net[0],c.devices[k].net[1]);
                        auto [u,v]=c.end(0);
                        if (prefix.empty() && anchor && (graph.signal[u] || graph.signal[v])) continue;
                        int next=gaps+(!prefix.empty() && prefix.back().end(1)!=c.end(0));
                        if (next>allowance) continue;
                        auto [x,y]=c.end(1);
                        if (!seen.insert({a.gate,u,v,x,y}).second) continue;
                        marked[0][i]=marked[1][j]=true;
                        prefix.push_back(c);
                        self(self,next);
                        prefix.pop_back();
                        marked[0][i]=marked[1][j]=false;
                    }
                }
        };
        enumerate(enumerate,0);
        if (leaf && options.empty() && g[0].size()<=8) {
            // A short group may have no common Euler path from the
            // rail pair. Enumerate alternate starts and at most one
            // break before falling back to the stochastic coupling.
            anchor=false;
            for (allowance=0;allowance<=1 && options.empty();++allowance) {
                limit=5000;
                enumerate(enumerate,0);
            }
        }
        if (options.empty()) {
            auto piece=graph;
            piece.bands=g;
            for (int j=0;j<24;++j) {
                auto edges=piece.pair(rng);
                couple(edges,graph,rng);
                auto samples=seed_cover(edges,1,rng);
                options.push_back(std::move(samples.front()));
            }
        }
    }
    return out;
}

// Join a short connected neighbourhood before forming a product trail.
// A signal shared as an output and an input is preferred to common
// controls. Each edge retains its identity through the subsequent cuts.
PairGroups neighbourhood(PairGroups groups,const Dual& graph,
                        const std::map<std::string,size_t>& owner,std::mt19937& rng) {
    struct Node {std::set<int> gate,sd;std::set<size_t> source;};
    std::vector<Node> nodes(groups.size());
    for (size_t i=0;i<groups.size();++i) for (const auto& band:groups[i]) for (const auto& edge:band) {
        if (graph.signal[edge.gate]) nodes[i].gate.insert(edge.gate);
        for (int n:edge.net) if (graph.signal[n]) nodes[i].sd.insert(n);
        auto id=owner.find(edge.fet->name);
        if (id!=owner.end()) nodes[i].source.insert(id->second);
    }
    auto link=[](const Node& a,const Node& b) {
        int v=0;
        for (int x:a.gate) v+=int(b.gate.count(x))+3*int(b.sd.count(x));
        for (int x:b.gate) v+=3*int(a.sd.count(x));
        return v;
    };
    int best=0;
    size_t x=0,y=0;
    for (size_t i=0;i<groups.size();++i) for (size_t j=0;j<i;++j) {
        if (nodes[i].source==nodes[j].source || groups[i][0].size()+groups[j][0].size()>12) continue;
        if (int weight=link(nodes[i],nodes[j])) {
            int rank=4*weight+int(rng()%8);
            if (rank>best) {best=rank;x=i;y=j;}
        }
    }
    if (!best) return {};
    auto append=[&](size_t i) {
        for (int p:{0,1}) groups[x][p].insert(groups[x][p].end(),groups[i][p].begin(),groups[i][p].end());
        groups[i]={};
    };
    append(y);
    if (rng()%2) {
        int score=0;size_t third=0;
        for (size_t i=0;i<groups.size();++i) {
            if (i==x || i==y || groups[i][0].size()+groups[x][0].size()>12) continue;
            int cost=link(nodes[x],nodes[i])+link(nodes[y],nodes[i]);
            if (cost>score) {score=cost;third=i;}
        }
        if (score) append(third);
    }
    groups.erase(std::remove_if(groups.begin(),groups.end(),[](const auto& g){return g[0].empty();}),groups.end());
    return groups;
}
// A component can expose the rail pair more than once. Cut only at such
// visits, then reassemble the fragments in the annealer. Breaking up a
// supply-only component avoids manufacturing mandatory rail-gate jobs
// simply because all of its MOSFETs were kept in one contiguous run.
Menus fragments(const Menus& menus,const Dual& graph,std::mt19937& rng,bool split_all,bool reopen) {
    Menus out;
    for (const auto& options:menus) {
        const auto& seq=options[rng()%options.size()];
        std::vector<Trail> parts;
        for (const auto& c:seq) {
            auto [a,b]=c.end(0);
            if (parts.empty() || (!graph.signal[a] && !graph.signal[b]) ||
                (reopen && parts.back().back().end(1)!=c.end(0))) parts.emplace_back();
            parts.back().push_back(c);
        }
        if (reopen && menus.size()==1 && parts.size()==1 && seq.size()>1) {
            const auto cut=seq.begin()+seq.size()/2;
            parts={Trail(seq.begin(),cut),Trail(cut,seq.end())};
        }
        if (parts.size()==1 || (!reopen && !split_all && graph.signal[seq.front().devices[0].gate])) {
            out.push_back(options);
        } else {
            for (const auto& part:parts) out.push_back({part});
        }
    }
    return out;
}
struct Instance {
    int group,option;
    bool flip;
};
using Plan=std::vector<std::vector<Instance>>;
// For a fixed order, component polarity is a two-state chain. Solve
// the orientation of all fragments jointly rather than requiring several
// individually uphill flips before a seam can disappear.
void maximize_joins(const Menus& menus,Plan& plan) {
    for (auto& row:plan) {
        std::vector<std::array<int,2>> predecessor(row.size());
        std::array<int,2> previous{};
        const int penalty=int(row.size())+1;
        auto face=[&](int j,bool flip,bool right) {
            const auto& item=row[j];
            const auto& path=menus[item.group][item.option];
            return flip==right ? path.front().end(0):path.back().end(1);
        };
        for (size_t j=0;j<row.size();++j) {
            auto next=previous;
            for (int b:{0,1}) {
                int v0=0,v1=0;
                if (j) {
                    auto left=face(j,b,false);
                    v0=previous[0]+penalty*(face(j-1,0,true)!=left);
                    v1=previous[1]+penalty*(face(j-1,1,true)!=left);
                }
                predecessor[j][b]=(v1<v0);
                next[b]=std::min(v0,v1)+(row[j].flip!=b);
            }
            previous=next;
        }
        int b=previous[1]<previous[0];
        for (size_t j=row.size();j--;) {
            row[j].flip=b;
            b=predecessor[j][b];
        }
    }
}
Cover realize(const Menus& menus,const Plan& plan) {
    Cover cover(plan.size());
    for (size_t i=0;i<plan.size();++i) {
        auto& t=cover[i];
        for (auto item:plan[i]) {
            auto& seq=menus[item.group][item.option];
            if (item.flip) {
                size_t start=t.size();
                t.insert(t.end(),seq.rbegin(),seq.rend());
                for (size_t k=start;k<t.size();++k) t[k].reverse();
            } else t.insert(t.end(),seq.begin(),seq.end());
        }
    }
    return cover;
}
void perturb(Plan& plan,const Menus& options,std::mt19937& rng) {
    auto& a=plan[rng()%plan.size()];
    auto& b=plan[rng()%plan.size()];
    size_t i=rng()%a.size();
    auto& item=a[i];
    switch (rng()%7) {
    case 0:item.option=rng()%options[item.group].size();break;
    case 1:item.flip=!item.flip;break;
    case 2:std::swap(item,b[rng()%b.size()]);break;
    default:
        size_t j=i+1;
        if (rng()%3) j+=rng()%(a.size()-i);
        if (rng()%2) {
            std::reverse(a.begin()+i,a.begin()+j);
            for (size_t k=i;k<j;++k) a[k].flip=!a[k].flip;
        }
        if (j-i==a.size()) break;
        std::vector<Instance> moved(a.begin()+i,a.begin()+j);
        a.erase(a.begin()+i,a.begin()+j);
        b.insert(b.begin()+rng()%(b.size()+1),moved.begin(),moved.end());
    }
}
bool identical(const Cover& a,const Cover& b) {
    for (size_t r=0;r<a.size();++r) {
        if (a[r].size()!=b[r].size()) return false;
        for (size_t j=0;j<a[r].size();++j) {
            const auto& x=a[r][j];
            const auto& y=b[r][j];
            if (x.end(0)!=y.end(0) || x.end(1)!=y.end(1) || x.devices[0].gate!=y.devices[0].gate) return false;
        }
    }
    return true;
}
}

Bank segment_bank(const Dual& graph,const PairGroups& groups,int rows,bool continuous,int steps,unsigned seed,
                  const PlacementFeedback& budget,bool leaf,const std::map<std::string,size_t>* owner) {
    // Adjacent rail-tied MOS gates require alternating MP anchors and
    // extra M0 jobs. When such a run is possible, expose its individual
    // stops as movable segments. Compare them with other component trails.
    // A component augmented with a supply-only edge can lose its
    // available rail end if each group is flipped independently.
    // Include the paired orientation chain for these mixed components.
    const bool mixed=std::any_of(groups.begin(),groups.end(),[&](const auto& pair){
        bool rail=false,active=false;
        for (const auto& band:pair) for (const auto& edge:band) {
            if (graph.signal[edge.net[0]] || graph.signal[edge.net[1]]) active=true;
            else rail=true;
        }
        return rail && active;
    });
    auto needs_stops=[](const auto& band) {
        return std::count_if(band.begin(),band.end(),[](const Edge& e){
            return n7::local_short(*e.fet) && n7::own_rail_diffusions(*e.fet);
        })>1;
    };
    // When the diffusion lower bound already requires breaks, exchanging
    // complete components moves both sides of a junction in one step.
    // Otherwise keep the uninterrupted-cover walk unless rail taps dominate.
    const bool broken=leaf || (!continuous && groups.size()>=size_t(2*rows));
    if (groups.size()<size_t(rows) ||
        (!broken && !needs_stops(graph.bands[0]) && !needs_stops(graph.bands[1])))
        return {};
    Bank bank;
    std::mt19937 rng(seed);
    auto stop=[&] {return Config::Clock::now()>=budget.deadline || (budget.cancelled && budget.cancelled());};
    auto nearby=owner ? neighbourhood(groups,graph,*owner,rng):PairGroups{};
    if (owner && nearby.empty()) return {};
    const auto full=menus(owner ? nearby:groups,graph,rng,budget,leaf);
    if (stop() || full.empty()) return {};
    int rounds=owner ? 6:14;
    for (int round=0;round<rounds;++round) {
        auto choices=fragments(full,graph,rng,round%2,owner);
        if (choices.size()<size_t(rows)) continue;
        const int cross=mixed ? 4+(round%5)*4 : rows>2 ? 8+(round%4)*4 : 19;
        Plan state(rows);
        std::vector<int> order(choices.size());
        std::iota(order.begin(),order.end(),0);
        std::shuffle(order.begin(),order.end(),rng);
        for (size_t i=0;i<order.size();++i) state[i%rows].push_back({order[i],0,false});
        if (mixed) maximize_joins(choices,state);
        auto score=measure(graph,realize(choices,state),cross,nullptr,true);
        int weight=round%3==0 ? 80:round%3==1 ? 30:12;
        for (int i=0;i<steps;++i) {
            if (i%64==0 && stop()) return {};
            auto next=state;
            perturb(next,choices,rng);
            if (mixed) maximize_joins(choices,next);
            auto cover=realize(choices,next);
            auto cost=measure(graph,cover,cross,nullptr,true);
            int delta=cost.energy(weight)-score.energy(weight);
            double t=std::exp(-5.*i/steps)*110;
            if (delta>0 && std::generate_canonical<double,32>(rng)>=std::exp(-delta/t)) continue;
            state=std::move(next);
            score=cost;
            if (i && delta==0) continue;
            auto& pool=bank[cost.width];
            int value=cost.wire+cost.breaks*8;
            if (pool.size()>=48 && value>=pool.rbegin()->first) continue;
            bool duplicate=false;
            auto [start,end]=pool.equal_range(value);
            for (auto at=start;at!=end;++at) {
                const bool same=identical(at->second,cover);
                if (same) {duplicate=true;break;}
            }
            if (duplicate) continue;
            pool.emplace(value,std::move(cover));
            if (pool.size()>48) pool.erase(std::prev(pool.end()));
        }
    }
    return bank;
}
}
