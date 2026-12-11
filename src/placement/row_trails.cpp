#include "placement/row_trails.hpp"
#include "placement/trail_cones.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/physical_tracks.hpp"

#include <cstdlib>
#include <limits>
#include <numeric>
#include <random>

namespace stdgen::placement {
namespace {
using Clock=std::chrono::steady_clock;
struct Edge { int drain,gate,source,cone; };
struct Step { int device; bool flip; };
using Band=std::vector<Step>;
using Trails=std::vector<Band>; // alternating N/P for each physical row

struct Graph {
    std::vector<Edge> edges;
    std::array<std::vector<int>,2> sides;
    std::vector<bool> signal;
    int cones=0;
    using Bank=std::array<std::vector<int>,2>;
    std::vector<Bank> banks;

    explicit Graph(const Cell& cell) {
        std::map<std::string,int> ids;
        auto id=[&](const std::string& net) {
            auto [it,added]=ids.emplace(net,ids.size());
            if (added) signal.push_back(!n7::rail(net));
            return it->second;
        };
        auto membership=repeated_port_cones(cell);
        for (const auto& f:cell.devices) {
            int i=edges.size(), cone=membership[i];
            sides[f.pmos].push_back(i);
            edges.push_back({id(f.drain),id(f.gate),id(f.source),cone});
            cones=std::max(cones,cone+1);
        }
        // A common gate can align a stack of identical N fingers and a
        // stack of identical P fingers even when their S/D orientations differ.
        std::map<int,Bank> by_gate;
        for (int side:{0,1}) for (int d:sides[side]) by_gate[edges[d].gate][side].push_back(d);
        for (auto& entry:by_gate) {
            const auto& bank=entry.second;
            if (bank[0].empty() || bank[0].size()!=bank[1].size()) continue;
            bool parallel=true;
            for (auto& band:bank) {
                const auto& first=edges[band.front()];
                for (int d:band) {
                    const auto& e=edges[d];
                    if (std::minmax(e.drain,e.source)!=std::minmax(first.drain,first.source))
                        parallel=false;
                }
            }
            if (parallel) banks.push_back(std::move(entry.second));
        }
    }
    int left(Step s) const { return s.flip ? edges[s.device].source:edges[s.device].drain; }
    int right(Step s) const { return s.flip ? edges[s.device].drain:edges[s.device].source; }
};

// Allocate each copy across one adjacent pair of rows. Split odd-sized
// bands toward the lighter row. Shared devices occupy the remaining sites.
std::vector<std::vector<int>> cone_slots(const Graph& g,int rows,const std::vector<int>& order) {
    std::vector<std::vector<int>> slots(2*rows);
    for (int side:{0,1}) {
        std::vector<int> counts(order.size());
        int shared=0;
        for (int device:g.sides[side]) {
            int c=g.edges[device].cone;
            if (c>=0) ++counts[c]; else ++shared;
        }
        for (size_t k=0;k<order.size();++k) {
            int c=order[k];
            int r=2*(int(k)*((rows+1)/2)/int(order.size()));
            int a=2*r+side,b=2*std::min(r+1,rows-1)+side;
            for (int i=0;i<counts[c];++i) {
                auto& lane=slots[slots[a].size()<=slots[b].size() ? a:b];
                lane.push_back(c);
            }
        }
        for (int i=0;i<shared;++i) {
            int light=side;
            for (int lane=side+2;lane<2*rows;lane+=2)
                if (slots[lane].size()<slots[light].size()) light=lane;
            slots[light].push_back(-1);
        }
    }
    return slots;
}

void stripe_banks(const Graph& g,int rows,std::mt19937& rng,Trails& bands,
                  std::array<std::vector<int>,2>& pending) {
    std::vector<bool> assigned(g.edges.size());
    auto banks=g.banks;
    std::shuffle(banks.begin(),banks.end(),rng);
    // Rotate the odd remainders between rows, keeping both polarities
    // in phase. A shared orientation exposes common seam MD landings.
    int first_row=0;
    for (auto& bank:banks) {
        int count=bank[0].size();
        if (count<rows) continue;
        for (int side:{0,1}) {
            bool phase=rng()%2;
            const auto& reference=g.edges[bank[side].front()];
            int start=phase ? reference.source:reference.drain;
            for (int i=0;i<count;++i) {
                int r=(first_row+i)%rows;
                auto& path=bands[2*r+side];
                auto d=bank[side][i];
                const auto& e=g.edges[d];
                bool flip=e.source==start;
                if (!path.empty()) {
                    int tail=g.right(path.back());
                    if (tail==e.source || tail==e.drain) flip=tail==e.source;
                }
                path.push_back({d,flip});
                assigned[d]=true;
            }
        }
        first_row=(first_row+count)%rows;
    }
    for (auto& pool:pending)
        pool.erase(std::remove_if(pool.begin(),pool.end(),[&](int d){return assigned[d];}),pool.end());
}

// Grow trails from a common pool of individual edges. Each band consumes its
// own share of that polarity. Opposite gates and neighboring rows guide the
// next choice but never require a whole electrical component to follow it.
Trails grow(const Graph& g,int rows,std::mt19937& rng,bool stripe) {
    Trails bands(2*rows);
    auto pending=g.sides;
    if (stripe && rows>1 && !g.cones) stripe_banks(g,rows,rng,bands,pending);
    std::vector<int> cones(g.cones);
    std::iota(cones.begin(),cones.end(),0);
    std::shuffle(cones.begin(),cones.end(),rng);
    auto regions=cones.empty() ? std::vector<std::vector<int>>{}:cone_slots(g,rows,cones);
    const bool clustered=g.cones>0;
    const int gate_weight=rng()%65;
    const int phase=rng()%2;
    for (int r=0;r<rows;++r) for (int k=0;k<2;++k) {
        int p=k^phase;
        auto& pool=pending[p];
        int target=clustered ? int(regions[2*r+p].size()):(int(pool.size())+rows-r-1)/(rows-r);
        auto& path=bands[2*r+p];
        for (int x=0;x<target;++x) {
            int tail=path.empty() ? -1:g.right(path.back());
            const auto& opposite=bands[2*r+1-p];
            int gate=path.size()<opposite.size() ? g.edges[opposite[path.size()].device].gate:-1;

            size_t best=0;
            bool flip=false;
            int best_score=-1;
            for (size_t j=0;j<pool.size();++j) {
                const auto& e=g.edges[pool[j]];
                bool share=tail==e.drain || tail==e.source;
                int score=120*int(share)+gate_weight*int(e.gate==gate)+int(rng()%64);
                if (clustered && e.cone!=regions[2*r+p][x]) continue;
                if (score<=best_score) continue;
                best_score=score; best=j;
                flip=share ? e.source==tail : bool(rng()%2);
            }
            path.push_back({pool[best],flip});
            pool[best]=pool.back();
            pool.pop_back();
        }
    }
    return bands;
}

// Reopen two trail intervals. Reversal exchanges both end nets. A same-side
// exchange between rows can move an individual parallel finger or a series
// path while retaining each physical device exactly once.
void mutate(Trails& bands,const Graph& graph,std::mt19937& rng) {
    int a=rng()%bands.size(), b=2*(rng()%(bands.size()/2))+a%2;
    auto& lhs=bands[a];
    auto& rhs=bands[b];
    if (lhs.empty() || rhs.empty()) return;
    size_t length=1+rng()%std::min(lhs.size(),rhs.size());
    size_t i=rng()%(lhs.size()-length+1), j=rng()%(rhs.size()-length+1);
    if (graph.cones) {
        // Keep each slice in its assigned window while reopening its runs.
        for (size_t h=0;h<length;++h) {
            auto other=a==b ? lhs[i+length-1-h]:rhs[j+h];
            if (graph.edges[lhs[i+h].device].cone!=graph.edges[other.device].cone) return;
        }
    }
    if (a==b) {
        std::reverse(lhs.begin()+i,lhs.begin()+i+length);
        for (size_t h=i;h<i+length;++h) lhs[h].flip=!lhs[h].flip;
    } else std::swap_ranges(lhs.begin()+i,lhs.begin()+i+length,rhs.begin()+j);
}

struct Span {
    int lo=std::numeric_limits<int>::max(),hi=-1,bottom=0,top=0;
    void add(int x,int row) {
        if (hi<0) bottom=top=row;
        lo=std::min(lo,x); hi=std::max(hi,x);
        bottom=std::min(bottom,row); top=std::max(top,row);
    }
};

struct Layout {
    Trails bands;
    std::vector<std::vector<int>> sites;
    int width=0;
    int cost=0;
    // Electrical stripe signatures deduplicate interchangeable fingers.
    std::vector<int> signature;
};

std::optional<Layout> pack(const Graph& g,Trails bands,int fixed,std::mt19937& rng,bool recessed) {
    Layout out;
    out.bands=std::move(bands);
    int breaks=0;
    for (const auto& path:out.bands) {
        auto& xs=out.sites.emplace_back();
        int x=0, tail=-1;
        for (Step step:path) {
            if (tail>=0 && tail!=g.left(step)) {x+=2; ++breaks;}
            xs.push_back(x++);
            tail=g.right(step);
        }
        out.width=std::max(out.width,x);
    }
    for (size_t b=0;b<out.bands.size();b+=2)
        if (out.bands[b].empty() && out.bands[b+1].empty()) return {};
    if (fixed && out.width>fixed) return {};
    if (fixed) out.width=fixed;
    const int stride=2*out.width+1;
    out.signature.assign(stride*out.bands.size(),-1);
    std::vector<Span> nets(g.signal.size()),cones(g.cones);
    int joins=0;
    for (size_t b=0;b<out.bands.size();++b) {
        auto& xs=out.sites[b];
        if (xs.empty()) continue;
        int slack=out.width-1-xs.back();
        if (slack) {
            // Spend spare sites inside an existing break, otherwise reopen
            // a join. A new internal break needs room for both PODE gates.
            std::vector<size_t> cuts;
            for (size_t i=1;i<xs.size();++i)
                if (xs[i]>xs[i-1]+1 || slack>=2) cuts.push_back(i);
            if (recessed && slack%3==1) {
                cuts.push_back(0);
                cuts.push_back(xs.size());
            }
            if (cuts.empty()) {
                if (slack%3) return {};
                cuts={0,xs.size()};
            }
            size_t cut=cuts[rng()%cuts.size()];
            for (size_t i=cut;i<xs.size();++i) xs[i]+=slack;
        }
        for (size_t j=0;j<xs.size();++j) {
            Step step=out.bands[b][j];
            auto& edge=g.edges[step.device];
            int x=2*xs[j], r=b/2;
            if (edge.cone>=0) cones[edge.cone].add(x,r);
            for (int net:{g.left(step),edge.gate,g.right(step)}) {
                out.signature[b*stride+x]=net;
                if (g.signal[net]) nets[net].add(x,r);
                ++x;
            }
        }
        // Merge common PO and signal MD across the actual facing bands.
        auto count_joins=[&](int other) {
            for (int x=0;x<stride;++x) {
                int net=out.signature[b*stride+x];
                if (net>=0 && g.signal[net] && net==out.signature[other*stride+x])
                    joins+=(x%2 ? 3:2);
            }
        };
        if (b%2) count_joins(b-1);
        if (b>=2 && b%2==(b/2)%2) count_joins(b-2);
    }
    out.cost=8*breaks-6*joins;
    for (auto span:nets) if (span.hi>=0)
        out.cost+=span.hi-span.lo+3*(span.top-span.bottom);
    for (auto span:cones) if (span.hi>=0)
        out.cost+=2*(span.hi-span.lo)+24*std::max(0,span.top-span.bottom-1);
    return out;
}

Placement materialize(const Layout& layout,const Cell& cell) {
    Placement out{{},{},2*layout.width};
    out.packed_rows=layout.bands.size()>2;
    out.from_row_trails=true;
    out.reported_width=out.width+1;
    for (size_t b=0;b<layout.bands.size();++b) {
        auto& side=b%2 ? out.p:out.n;
        for (size_t j=0;j<layout.bands[b].size();++j) {
            Step step=layout.bands[b][j];
            side.push_back({cell.devices[step.device],2*layout.sites[b][j],step.flip,int(b/2)});
        }
    }
    return out;
}
}

std::vector<Placement> row_trail_candidates(const Cell& cell,const Config& cfg,const PlacementFeedback* feedback) {
    using Rank=std::pair<int,int>;
    std::multimap<Rank,Layout> pool;
    if (cfg.rows<1 || size_t(cfg.rows)>cell.devices.size()) return {};
    const auto n=static_cast<long long>(cell.devices.size());
    constexpr long long proposal_work=12000000;
    const int fixed=cfg.fixed_width_nm ? cfg.fixed_width_nm/57-2:0;
    if (cfg.fixed_width_nm && fixed<=0) return {};
    long long grid_sites=1LL*cfg.rows*std::max(fixed,1);
    const int samples=std::min(24000LL,proposal_work/std::max(n*n,grid_sites));
    if (!samples || grid_sites>proposal_work/64) return {};
    const auto stop=[&] {
        return feedback && (Clock::now()>=feedback->deadline || (feedback->cancelled && feedback->cancelled()));
    };
    if (stop()) return {};
    Graph graph(cell);
    if (graph.sides[0].empty() || graph.sides[1].empty()) return {};
    unsigned seed=1;
    if (const char* env=std::getenv("STDGEN_SEED")) seed=std::stoul(env);
    std::mt19937 rng(seed);
    for (int i=0;i<samples;++i) {
        if (stop()) return {};
        Trails bands;
        if (i%3 && !pool.empty()) {
            auto parent=pool.begin();
            std::advance(parent,rng()%pool.size());
            bands=parent->second.bands;
            mutate(bands,graph,rng);
        } else bands=grow(graph,cfg.rows,rng,i%2);
        auto layout=pack(graph,std::move(bands),fixed,rng,cfg.rows>1 && i>=samples/2);
        if (!layout) continue;
        Rank rank{layout->width,layout->cost};
        constexpr size_t capacity=64;
        if (pool.size()==capacity && rank>=pool.rbegin()->first) continue;
        auto [lo,hi]=pool.equal_range(rank);
        if (std::any_of(lo,hi,[&](const auto& e){return e.second.signature==layout->signature;})) continue;
        pool.emplace(rank,std::move(*layout));
        if (pool.size()>capacity) pool.erase(std::prev(pool.end()));
    }
    std::multimap<std::tuple<int,int,int>,Placement> screened;
    for (const auto& [rank,layout]:pool) {
        if (stop()) break;
        auto p=materialize(layout,cell);
        bool legal=true;
        for (int r=0;r<cfg.rows && legal;++r) {
            auto row=n7::row_view(p,r);
            n7::RowGeometry geometry;
            n7::draw(geometry,row,{});
            std::string reason;
            legal=n7::budget_od(geometry,row,reason) && n7::supply_gates_connected(row);
        }
        if (!legal) continue;
        int demand=0;
        if (cfg.rows>1) {
            auto contour=p;
            contour.plan_contacts=true;
            contour.extend_pode=true;
            bool rejected=false;
            auto inputs=n7::prepare_row_route(cell,contour,cfg,rejected);
            for (int r=0;!inputs && !cfg.sat_fallback && r<cfg.rows;++r) {
                contour.signal_bridge_row=r;
                inputs=n7::prepare_row_route(cell,contour,cfg,rejected);
            }
            if (!inputs || rejected) continue;
            demand=n7::contact_demand(*inputs);
        }
        screened.emplace(std::make_tuple(rank.first,demand,rank.second),std::move(p));
    }
    std::vector<Placement> result;
    for (auto& entry:screened) result.push_back(std::move(entry.second));
    return result;
}
}
