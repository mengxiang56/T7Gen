#include "search_log.hpp"
#include "placement/sa_global.hpp"
#include "tech/tsmc7/diffusion_seams.hpp"
#include "tech/tsmc7/native_contacts.hpp"
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <random>
#include <tuple>

namespace stdgen::placement {
namespace {
using Clock = std::chrono::steady_clock;
struct Block {
    int id, candidate=0;
    bool flipped=false;
};
struct Row {
    std::vector<Block> order;
    int shift=0;
};

struct Device {
    int x;
    std::array<int,3> pins;
};
struct Profile {
    using Bands=std::array<std::vector<Device>,2>;
    const Placement& layout;
    std::array<Bands,2> oriented; // each band runs from its left to its right diffusion
};
struct Circuit {
    std::vector<std::vector<Profile>> blocks;
    std::map<std::string,int> ids;
    std::vector<bool> signal{false}; // zero denotes a vacant site
    int net_id(const std::string& name) {
        auto [it,added]=ids.emplace(name,static_cast<int>(signal.size()));
        if (added) signal.push_back(!n7::rail(name) && name!="VBB" && name!="VPP");
        return it->second;
    }
    bool compatible(int a,int b) const {
        return !a || !b || a==b || (signal[a] && signal[b]);
    }
    bool load(Profile& profile,size_t block,size_t shape) {
        const auto& p=profile.layout;
        if (p.width<2 || p.width%2 || (p.n.empty() && p.p.empty())) return false;
        std::vector<int> n_gates(p.width/2);
        for (int side:{0,1}) {
            auto& band=profile.oriented[0][side];
            for (const auto& d:side ? p.p : p.n) {
                const auto& f=d.fet;
                if (d.x<0 || d.x%2 || d.x>p.width-2 || f.pmos!=bool(side)) return false;
                const int gate=net_id(f.gate);
                if (side && !compatible(n_gates[d.x/2],gate)) return false;
                if (!side) n_gates[d.x/2]=gate;
                band.push_back({d.x,{net_id(d.flipped ? f.source:f.drain),gate,
                                      net_id(d.flipped ? f.drain:f.source)}});
            }
            std::sort(band.begin(),band.end(),[](const Device& a,const Device& b){return a.x<b.x;});
            for (size_t i=1;i<band.size();++i) {
                const auto& prev=band[i-1];
                const auto& next=band[i];
                if (next.x==prev.x || (next.x==prev.x+2 && next.pins[0]!=prev.pins[2])) return false;
            }
            for (auto it=band.rbegin();it!=band.rend();++it)
                profile.oriented[1][side].push_back({p.width-it->x-2,{it->pins[2],it->pins[1],it->pins[0]}});
        }
        Placement mirror=p;
        for (auto* band:{&mirror.n,&mirror.p}) for (auto& d:*band) {
            d.x=p.width-d.x-2;
            d.flipped=!d.flipped;
        }
        // The existential tiling proof is reflection invariant on the CPP
        // grid. Keep a profile if either orientation admits a completion.
        std::string reason,reflected;
        if (!n7::local_od_ok(p,reason) && !n7::local_od_ok(mirror,reflected)) {
            search_log("enclosed-od rejected source=sa block=",block," shape=",shape,
                       " intended_columns=",p.width," printed_cpp=",n7::width(p)/n7::pitch,
                       " forward=",reason," mirror=",reflected);
            return false;
        }
        return true;
    }
    explicit Circuit(const BlockAlternatives& alternatives) {
        for (const auto& choices:alternatives) {
            auto& profiles=blocks.emplace_back();
            for (const auto& p:choices) {
                Profile profile{p,{}};
                if (load(profile,blocks.size()-1,&p-choices.data())) profiles.push_back(std::move(profile));
            }
        }
    }
};

struct Span {
    int first=std::numeric_limits<int>::max(), last=-1, count=0;
    void add(int x) { first=std::min(first,x); last=std::max(last,x); ++count; }
};
struct PackedRow {
    std::vector<int> origins;
    std::vector<Span> nets;
    std::array<std::vector<int>,2> gates,diffusions;
    std::array<Span,2> extents;
    int end=0, breaks=0, splits=0, peak=0, run=0;
};

PackedRow pack(const Circuit& circuit,const Row& row) {
    PackedRow out;
    out.nets.resize(circuit.signal.size());
    std::array<int,2> right_net{};
    for (const auto& block:row.order) {
        const auto& bands=circuit.blocks[block.id][block.candidate].oriented[block.flipped];
        int origin=row.shift;
        for (int side:{0,1}) {
            if (bands[side].empty() || !out.extents[side].count) continue;
            const auto& first=bands[side].front();
            const int gap=right_net[side]==first.pins[0] ? 0 : 4;
            origin=std::max(origin,out.extents[side].last+gap-first.x);
        }
        auto fits=[&](int at) {
            for (int side:{0,1}) {
                const auto& band=bands[side];
                if (band.empty()) continue;
                // Sliding off a shared diffusion opens a break with two PODE sites.
                if (out.extents[side].count && at+band.front().x==out.extents[side].last+2) return false;
                const auto& opposite=out.gates[1-side];
                for (const auto& d:band) {
                    const size_t site=(at+d.x)/2;
                    if (site>=opposite.size()) break;
                    // Do not synthesize unchecked cross-block split-gate columns:
                    // worker.py by_gate allows at most one gate contact per (row, col).
                    if (opposite[site] && opposite[site]!=d.pins[1]) return false;
                }
            }
            return true;
        };
        while (!fits(origin)) origin+=2;
        out.origins.push_back(origin);
        for (int side:{0,1}) if (!bands[side].empty())
            out.end=std::max(out.end,origin+bands[side].back().x+2);
        for (int side:{0,1}) {
            out.gates[side].resize(out.end/2);
            out.diffusions[side].resize(out.end/2+1);
        }
        for (int side:{0,1}) {
            const auto& band=bands[side];
            if (band.empty()) continue;
            right_net[side]=band.back().pins[2];
            auto& extent=out.extents[side];
            for (const auto& d:band) {
                const int x=origin+d.x;
                out.breaks+=extent.count && extent.last!=x;
                extent.add(x);
                extent.add(x+2);
                const int other=out.gates[1-side][x/2];
                out.splits+=other && other!=d.pins[1];
                out.gates[side][x/2]=d.pins[1];
                for (int k:{0,1,2}) {
                    int net=d.pins[k];
                    if (k!=1) {
                        auto& diffusion=out.diffusions[side][(x+k)/2];
                        if (diffusion==net) continue; // one shared physical diffusion
                        diffusion=net;
                    }
                    // Either polarity can be the second half of a shared gate.
                    if (k==1 && other==net) continue;
                    if (circuit.signal[net]) out.nets[net].add(x+k);
                }
            }
        }
    }
    std::vector<int> delta(out.end/2+2);
    for (const auto& span:out.nets) if (span.count) {
        const int first=span.first/2+1, stop=(span.last+1)/2;
        if (first<stop) {++delta[first]; --delta[stop];}
    }
    int load=0,run=0;
    for (int change:delta) {
        load+=change;
        run=load>4 ? run+1:0;
        out.peak=std::max(out.peak,load);
        out.run=std::max(out.run,run);
    }
    return out;
}

struct Score {
    int bridges=0, width=0, violations=0, breaks=0, splits=0, common=0, crossing=0, peak=0, run=0;
    int branches=0;
    long long hpwl=0, fanout_cost=0, edge_cost=0;
    long long cost(bool fanout) const {
        return edge_cost+800LL*violations+12LL*width+8LL*breaks+12LL*splits+36LL*branches+
               16LL*crossing+24LL*std::max(0,peak-4)+8LL*run+3LL*(hpwl+(fanout ? fanout_cost:0));
    }
};

int boundary_violations(const PackedRow& row,int width,bool first_stripe) {
    int violations=0;
    for (int side:{0,1}) {
        const auto& band=row.extents[side];
        if (!n7::right_fill_reachable(band.last,row.extents[1-side].last,width)) ++violations;
        if (first_stripe && band.last>=0 && row.extents[1-side].last<band.last+6 &&
            (width-band.last)%6==2) ++violations;
    }
    if (first_stripe) {
        const auto& a=row.extents[0];const auto& b=row.extents[1];
        violations+=((a.first!=0 || b.first!=0) && std::min(a.first,b.first)<6);
        violations+=((a.last!=width || b.last!=width) && std::max(a.last,b.last)>width-6);
        return violations;
    }
    // One recessed site is printable without filler. Two sites leave
    // insufficient space for a FILL3 and its 46 nm OD clearance.
    for (const auto& band:row.extents) {
        violations+=(band.first==4)+(width-band.last==4);
    }
    return violations;
}

Score evaluate(const Circuit& circuit,const std::vector<PackedRow>& rows,int fixed_width,bool first_stripe) {
    Score s;
    for (const auto& r:rows) s.width=std::max(s.width,r.end);
    if (fixed_width>=0) {
        s.violations=std::max(0,s.width-fixed_width);
        s.width=fixed_width;
    }
    std::vector<int> merged(circuit.signal.size());
    for (size_t r=0;r<rows.size();++r) {
        const auto& row=rows[r];
        if (row.origins.empty() && circuit.blocks.size()>=rows.size()) ++s.violations;
        s.breaks+=row.breaks;
        s.splits+=row.splits;
        s.peak=std::max(s.peak,row.peak);
        s.run=std::max(s.run,row.run);
        s.violations+=boundary_violations(row,s.width,first_stripe);
        if (!r) continue;
        const auto& below=rows[r-1];
        const int near=r%2; // same facing polarity on both sides of this seam
        const auto& upper=row.diffusions[near];
        const auto& lower=below.diffusions[near];
        for (size_t site=0;site<std::min(upper.size(),lower.size());++site) {
            int net=upper[site];
            if (net==lower[site] && circuit.signal[net]) {++s.bridges; ++merged[net];}
        }
        for (size_t site=0;site<std::min(row.gates[near].size(),below.gates[near].size());++site) {
            auto owner=[&](const PackedRow& band) {
                const int n=band.gates[near][site];
                return n ? n:band.gates[1-near][site];
            };
            const int net=owner(row);
            if (circuit.signal[net] && net==owner(below)) {++s.common; ++merged[net];}
        }
    }
    for (size_t net=1;net<circuit.signal.size();++net) {
        int total=0,most=0,lo=std::numeric_limits<int>::max(),hi=-1,first_row=-1,last_row=-1;
        for (size_t r=0;r<rows.size();++r) {
            const auto& span=rows[r].nets[net];
            if (!span.count) continue;
            lo=std::min(lo,span.first); hi=std::max(hi,span.last);
            if (first_row<0) first_row=r;
            last_row=r;
            total+=span.count;
            most=std::max(most,span.count);
        }
        if (!total) continue;
        const int branches=std::max(0,total-merged[net]-1);
        s.branches+=branches;
        s.fanout_cost+=1LL*branches*(hi-lo)/3+1LL*branches*(branches-1);
        s.crossing+=std::max(0,total-most-merged[net]);
        // A row pitch is about eight horizontal half-CPP columns.
        s.hpwl+=hi-lo+8LL*(last_row-first_row);
    }
    return s;
}

PackingKey signature(const Circuit& circuit,const std::vector<Row>& state,
                     const std::vector<PackedRow>& packed,int width) {
    PackingKey key(1+4*circuit.blocks.size()),mirror(key);
    key[0]=mirror[0]=width;
    for (size_t r=0;r<state.size();++r) for (size_t i=0;i<state[r].order.size();++i) {
        const auto& b=state[r].order[i];
        const int offset=1+4*b.id, x=packed[r].origins[i];
        key[offset]=mirror[offset]=r;
        key[offset+1]=mirror[offset+1]=b.candidate;
        key[offset+2]=x;
        mirror[offset+2]=width-x-circuit.blocks[b.id][b.candidate].layout.width;
        key[offset+3]=b.flipped;
        mirror[offset+3]=!b.flipped;
    }
    return std::min(key,mirror);
}

Placement materialize(const Circuit& circuit,const std::vector<Row>& rows,
                      const std::vector<PackedRow>& packed,int width) {
    Placement out{{},{},width};
    out.reported_width=width+1;
    out.packed_rows=true;
    for (size_t r=0;r<rows.size();++r) for (size_t i=0;i<rows[r].order.size();++i) {
        const auto& b=rows[r].order[i];
        const auto& p=circuit.blocks[b.id][b.candidate].layout;
        for (const auto* band:{&p.p,&p.n}) for (auto d:*band) {
            if (b.flipped) {d.x=p.width-d.x-2; d.flipped=!d.flipped;}
            d.x+=packed[r].origins[i]; d.row=r;
            (d.fet.pmos ? out.p:out.n).push_back(std::move(d));
        }
    }
    for (auto* band:{&out.n,&out.p})
        std::sort(band->begin(),band->end(),[](const Placed& a,const Placed& b) {
            return std::tie(a.row,a.x)<std::tie(b.row,b.x);
        });
    return out;
}

int printed_islands(const Placement& p,int rows,bool first_stripe) {
    int count=0;
    for (int r=0;r<rows;++r) {
        auto band=n7::row_view(p,r);
        n7::RowGeometry g;
        n7::draw(g,band,{});
        std::string failure;
        if (!n7::budget_od(g,band,failure)) return -1;
        if (first_stripe && !n7::first_stripe_edges(g,n7::width(band))) return -1;
        count+=std::count_if(g.boxes.begin(),g.boxes.end(),[](const auto& b) {
            return b.layer==6 && b.mask==0;
        });
    }
    return count;
}

// A restart is a movable state. Use its width and edge environment to
// initialize the annealer. Internal PODE spacing and projected flanks are
// checked on every candidate admitted to its archive by printed_islands.
int edge_seed_islands(const Placement& p,bool first_stripe) {
    n7::RowGeometry g;
    n7::draw(g,p,{});
    const auto bands=n7::tile_od(g,p);
    const int w=n7::width(p);
    int count=0;
    for (const auto& band:bands) {
        count+=int(band.size());
        if (band.empty()) return -1;
        int left=band.front().first,right=w-band.back().second;
        if (!n7::logic_od_edge(left) || !n7::logic_od_edge(right)) return -1;
        if (first_stripe && (left!=n7::edge_od || right!=n7::edge_od)) return -1;
        for (size_t i=1;i<band.size();++i)
            if (band[i].first-band[i-1].second>554) return -1;
    }
    return count;
}

// A one-site SA move cannot cross an edge that needs a whole FILL3.
// At a common trial width, row translations are independent until routing.
// Seed a restart with a printed witness for each row, without a Cartesian search.
std::optional<int> align_row_edges(const Circuit& circuit,std::vector<Row>& state,
        std::vector<PackedRow>& packed,int fixed,std::mt19937& rng,const PlacementFeedback& feedback,bool first_stripe) {
    int minimum=0;
    for (const auto& row:packed) minimum=std::max(minimum,row.end);
    const int limit=fixed>=0 ? fixed : minimum+12; // one FILL3 on each side
    for (int width=fixed>=0 ? fixed : minimum;width<=limit;width+=2) {
        auto aligned=state;
        size_t r=0;
        for (;r<state.size();++r) {
            auto trial=state[r];
            bool found=false;
            for (int orientation=0;orientation<2 && !found;++orientation) {
                if (orientation) {
                    std::reverse(trial.order.begin(),trial.order.end());
                    for (auto& block:trial.order) block.flipped=!block.flipped;
                }
                trial.shift=0;
                const int slack=width-pack(circuit,trial).end;
                std::vector<int> shifts;
                for (int shift=0;shift<=slack;shift+=2) shifts.push_back(shift);
                std::shuffle(shifts.begin(),shifts.end(),rng);
                for (int shift:shifts) {
                    if (Clock::now()>=feedback.deadline || (feedback.cancelled && feedback.cancelled())) return {};
                    trial.shift=shift;
                    auto row=pack(circuit,trial);
                    if (boundary_violations(row,width,first_stripe)) continue;
                    if (edge_seed_islands(materialize(circuit,{trial},{row},width),first_stripe)<0) continue;
                    aligned[r]=trial;
                    found=true;
                    break;
                }
            }
            if (!found) break;
        }
        if (r==state.size()) {
            state=std::move(aligned);
            for (size_t i=0;i<state.size();++i) packed[i]=pack(circuit,state[i]);
            return width;
        }
    }
    return {};
}

bool move(Row& row,const Circuit& circuit,std::mt19937& rng,int max_shift,unsigned kind) {
    auto& order=row.order;
    if (order.empty()) return false;
    const int i=rng()%order.size(), j=rng()%order.size();
    auto& b=order[i];
    switch (kind) {
    case 0: std::swap(order[i],order[j]); return i!=j;
    case 1: {
        Block item=b;
        order.erase(order.begin()+i); order.insert(order.begin()+j,item); return i!=j;
    }
    case 2: b.flipped=!b.flipped; return true;
    case 3: {
        int count=circuit.blocks[b.id].size();
        if (count<2) return false;
        b.candidate=(b.candidate+1+rng()%(count-1))%count;
        return true;
    }
    default: {
        int next=row.shift+(rng()%2 ? 2:-2);
        if (next<0 || next>max_shift) return false;
        row.shift=next; return true;
    }
    }
}

// The caller orders these rows by occupied width, excluding their translations.
bool move_between(Row& wider,Row& narrower,std::mt19937& rng) {
    if (wider.order.empty()) return false;
    auto from=wider.order.begin()+rng()%wider.order.size();
    if (wider.order.size()>1 && (narrower.order.empty() || rng()%2)) {
        auto at=narrower.order.begin()+rng()%(narrower.order.size()+1);
        narrower.order.insert(at,*from);
        wider.order.erase(from);
        return true;
    }
    if (narrower.order.empty()) return false;
    std::swap(*from,narrower.order[rng()%narrower.order.size()]);
    return true;
}
}

std::vector<PackedCandidate> sa_candidates(const Cell& cell,const BlockAlternatives& alternatives,
        const std::vector<int>& rows,const Config& cfg,const PlacementFeedback& feedback,
        unsigned seed,unsigned quota,const std::set<PackingKey>& submitted,bool fanout,bool first_stripe,bool fixed_pair,bool repacking) {
    auto expired=[&]{return (feedback.cancelled && feedback.cancelled()) || Clock::now()>=feedback.deadline;};
    if (expired()) return {};
    const Circuit circuit(alternatives);
    for (const auto& choices:circuit.blocks) if (choices.empty()) return {};
    std::vector<Row> initial(cfg.rows);
    for (size_t i=0;i<rows.size();++i) initial.at(rows[i]).order.push_back({int(i)});
    const int fixed=cfg.fixed_width_nm ? 2*(cfg.fixed_width_nm/57-2):-1;
    std::mt19937 rng(seed);
    const size_t capacity=std::max(8u,quota*3);
    using Rank=std::pair<long long,PackingKey>;
    std::map<Rank,PackedCandidate> pool;
    auto collect=[&](const auto& state,const auto& packed,const Score& s) {
        if (s.violations || (pool.size()==capacity && s.cost(fanout)>pool.rbegin()->first.first)) return;
        auto key=signature(circuit,state,packed,s.width);
        Rank rank{s.cost(fanout),key};
        if (submitted.count(key) || pool.count(rank)) return;
        auto p=materialize(circuit,state,packed,s.width);
        int islands=0;
        if (first_stripe) {
            for (int r=0;r<cfg.rows;++r) {
                int n=edge_seed_islands(n7::row_view(p,r),true);
                if (n<0) return;
                islands+=n;
            }
        } else {
            islands=printed_islands(p,cfg.rows,false);
            if (islands<0) return;
        }
        pool.emplace(std::move(rank),PackedCandidate{std::move(p),std::move(key),s.breaks,islands,s.common,s.bridges,
                     s.crossing,s.peak,s.run,s.branches,s.fanout_cost,false,false});
        if (pool.size()>capacity) pool.erase(std::prev(pool.end()));
    };
    // Fixed work per restart makes the archive independent of machine speed.
    // An expired caller deadline cancels the batch, never emits a partial ranking.
    const size_t work_per_move=cell.devices.size()+circuit.signal.size()*cfg.rows;
    const int steps=std::min(std::clamp(int(rows.size())*300,2400,8000),
                             int(std::max<size_t>(64,4000000/std::max<size_t>(1,work_per_move))));
    // A diffusion assignment already accounts for N/P load and crossing
    // nets. Keep its components on their selected rows during this anneal.
    auto assess=[&](const std::vector<PackedRow>& packed,int width) {
        auto score=evaluate(circuit,packed,width,first_stripe);
        if (repacking) {
            // While packing left to right, avoid starting a shared PO run
            // immediately after two different occupied gates. Both owners
            // may need MP on the cut endpoint. This is only a soft cost:
            // the opposite side, PODE and legal landings are checked later.
            for (size_t r=1;r<packed.size();++r) {
                const auto& a=packed[r-1];
                const auto& b=packed[r];
                int side=r%2;
                bool different=false;
                for (size_t x=0;x<std::min(a.gates[side].size(),b.gates[side].size());++x) {
                    auto gate=[&](const PackedRow& row) {
                        int near=row.gates[side][x];
                        return near ? near:row.gates[1-side][x];
                    };
                    int u=gate(a),v=gate(b);
                    if (different && u && u==v) score.edge_cost+=132;
                    different=u && v && u!=v;
                }
            }
        }
        if (fixed_pair) score.edge_cost=36LL*score.width+24LL*score.breaks;
        return score;
    };
    for (int restart=0;restart<(fixed_pair ? 2:4);++restart) {
        auto state=initial;
        std::vector<PackedRow> packed;
        for (auto& r:state) {
            if (restart) std::shuffle(r.order.begin(),r.order.end(),rng);
            packed.push_back(pack(circuit,r));
        }
        if (restart && pool.empty()) {
            if (auto width=align_row_edges(circuit,state,packed,fixed,rng,feedback,first_stripe))
                collect(state,packed,assess(packed,*width));
        }
        auto current=assess(packed,fixed);
        collect(state,packed,current);
        for (int i=0;i<steps;++i) {
            if (!(i%32) && expired()) return {};
            size_t r=rng()%state.size();
            const unsigned kind=rng()%(!fixed_pair && state.size()>1 ? 6 : 5);
            size_t other=r;
            auto proposal=state[r];
            Row second;
            PackedRow second_packed;
            if (kind==5) {
                other=(r==0 || (r+1<state.size() && rng()%2)) ? r+1 : r-1;
                second=state[other];
                bool wider=packed[r].end-proposal.shift>=packed[other].end-second.shift;
                if (!move_between(wider ? proposal : second,wider ? second : proposal,rng)) continue;
                second_packed=pack(circuit,second);
                std::swap(second_packed,packed[other]); std::swap(second,state[other]);
            } else {
                // Allow two extra FILL3 pitches beyond existing whitespace.
                int max_shift=fixed>=0 ? fixed : current.width-packed[r].end+proposal.shift+12;
                if (!move(proposal,circuit,rng,max_shift,kind)) continue;
            }
            auto changed=pack(circuit,proposal);
            std::swap(changed,packed[r]); std::swap(proposal,state[r]);
            auto score=assess(packed,fixed);
            collect(state,packed,score);
            const double t=std::exp(-5.0*i/steps)*500;
            const auto delta=score.cost(fanout)-current.cost(fanout);
            if (delta<=0 || std::generate_canonical<double,32>(rng)<std::exp(-double(delta)/t))
                current=score;
            else {
                std::swap(changed,packed[r]); std::swap(proposal,state[r]);
                if (kind==5) {
                    std::swap(second_packed,packed[other]); std::swap(second,state[other]);
                }
            }
        }
    }
    // Within the feasible group, preserve the archive's routing-demand order.
    std::vector<PackedCandidate> result;
    // A single automatic-width fanout representative may trade area for
    // easier contacts. Rank that trade using the actual merged jobs. At a
    // fixed footprint the annealer already ranks by branch span and crossings.
    const bool fanout_contacts=!fixed_pair && fanout && quota==1 && !cfg.fixed_width_nm;
    for (auto& entry:pool) {
        if (expired()) return {};
        auto& c=entry.second;
        if (first_stripe && printed_islands(c.layout,cfg.rows,true)<0) continue;
        // Rank fixed pairs using the same contact plan as tile_pool. It
        // never installs the optional bridge explored by the fanout search.
        if (fixed_pair) c.layout.plan_contacts=c.layout.extend_pode=true;
        auto contour=c.layout;
        if (fanout_contacts) {
            contour.plan_contacts=true;
            contour.extend_pode=!cfg.sat_fallback;
        }
        auto inputs=n7::prepare_row_route(cell,contour,cfg,c.double_mp);
        for (int r=0;!inputs && fanout_contacts && !first_stripe && !cfg.sat_fallback && r<cfg.rows;++r) {
            contour.signal_bridge_row=r;
            inputs=n7::prepare_row_route(cell,contour,cfg,c.double_mp);
        }
        if (fixed_pair && inputs) {
            std::string reason;
            if (n7::compulsory_cut_failure(*inputs,reason)) inputs.reset();
        }
        c.route_inputs=bool(inputs);
        if (inputs && (fixed_pair || fanout_contacts)) c.contact_demand=n7::contact_demand(*inputs);
        result.push_back(std::move(c));
    }
    std::stable_sort(result.begin(),result.end(),[](const auto& a,const auto& b) {
        auto rank=[](const auto& c) {
            return std::make_tuple(!c.route_inputs,c.double_mp,c.contact_demand);
        };
        return rank(a)<rank(b);
    });
    if (result.size()>quota) result.resize(quota);
    return result;
}

namespace {
// Each maximal diffusion-sharing run can be mirrored as a unit. Retain
// its gate sequence so all poly components and device sites stay put.
struct Island {
    bool high;
    size_t first,end;
};

std::vector<Island> reversible_islands(const Placement& p) {
    std::vector<Island> out;
    for (bool high:{false,true}) {
        const auto& band=high ? p.p:p.n;
        for (size_t first=0;first<band.size();) {
            size_t end=first+1;
            while (end<band.size() && band[end].row==band[first].row &&
                   band[end].x==band[end-1].x+2) ++end;
            bool same=true,changed=false;
            for (size_t i=first;i<end;++i) {
                const auto& a=band[i];
                const auto& b=band[first+(end-1-i)];
                same &= a.fet.gate==b.fet.gate;
                changed |= (a.flipped ? a.fet.source:a.fet.drain)!=(b.flipped ? b.fet.drain:b.fet.source);
            }
            if (same && changed) out.push_back({high,first,end});
            first=end;
        }
    }
    return out;
}
}

std::vector<Placement> diffusion_phases(const Placement& p,unsigned seed,unsigned count) {
    const auto islands=reversible_islands(p);
    std::vector<Placement> result;
    if (islands.empty()) return result;
    std::mt19937 rng(seed);
    for (unsigned i=0;i<count;++i) {
        Placement changed=p;
        auto order=islands;
        std::shuffle(order.begin(),order.end(),rng);
        size_t flips=1+rng()%std::max<size_t>(1,order.size()/2);
        for (size_t j=0;j<flips;++j) {
            const auto& run=order[j];
            auto& band=run.high ? changed.p:changed.n;
            const int axis=band[run.first].x+band[run.end-1].x;
            for (size_t id=run.first;id<run.end;++id) {
                band[id].x=axis-band[id].x;
                band[id].flipped=!band[id].flipped;
            }
            std::reverse(band.begin()+run.first,band.begin()+run.end);
        }
        result.push_back(std::move(changed));
        if (islands.size()==1) break;
    }
    return result;
}

std::vector<Placement> sa_layouts(const Cell& cell,const BlockAlternatives& alternatives,
        const std::vector<int>& rows,const Config& cfg,const PlacementFeedback& feedback,
        unsigned order_limit,std::set<PackingKey>& submitted,bool fanout_first,unsigned visit) {
    unsigned seed=1;
    if (auto env=std::getenv("STDGEN_SEED")) seed=std::stoul(env);
    if (submitted.size()>=order_limit) return {};
    const unsigned quota=order_limit-submitted.size();
    const unsigned search_seed=seed+submitted.size()+visit;
    // Keep the near-edge and recessed search spaces from displacing one
    // another in the small SA archive. Both face the same printed checks.
    const bool first_stripe=submitted.size()%2==0;
    auto pool=sa_candidates(cell,alternatives,rows,cfg,feedback,search_seed,quota,submitted,fanout_first,first_stripe);
    if (pool.empty() && first_stripe)
        pool=sa_candidates(cell,alternatives,rows,cfg,feedback,search_seed,quota,submitted,fanout_first,false);
    const bool multirow_population=cfg.rows>=2 && !cfg.negotiated_routing;
    // Reserve room for both objectives, even when both archives found
    // the same minimum. Each packing key consumes the order quota once.
    if (!pool.empty() && multirow_population && quota>1) {
        auto excluded=submitted;
        excluded.insert(pool.front().key);
        auto fanout=sa_candidates(cell,alternatives,rows,cfg,feedback,search_seed,quota/2,excluded,true);
        for (const auto& c:fanout) {
            auto duplicate=std::find_if(pool.begin(),pool.end(),[&](const auto& prior){return prior.key==c.key;});
            if (duplicate!=pool.end()) pool.erase(duplicate);
        }
        pool.insert(pool.begin()+1,std::make_move_iterator(fanout.begin()),std::make_move_iterator(fanout.end()));
        if (pool.size()>quota) pool.resize(quota);
    }
    if (Clock::now()>=feedback.deadline) return {};
    search_log("sa-pool candidates=",pool.size()," quota=",quota," seed=",search_seed);
    // Route the ranked packings first, then try electrical phases at the same width.
    std::vector<Placement> layouts;
    layouts.reserve(pool.size());
    for (auto& c:pool) layouts.push_back(std::move(c.layout));
    if (multirow_population) {
        std::vector<Placement> contractions;
        for (size_t i=0;i<pool.size();++i) {
            auto phases=diffusion_phases(layouts[i],search_seed+pool.size()+i,3);
            for (auto& p:phases) {
                auto compact=n7::compact_diffusion_seams(p,cfg.rows,cfg.fixed_width_nm!=0);
                layouts.push_back(std::move(p));
                contractions.insert(contractions.end(),std::make_move_iterator(compact.begin()),std::make_move_iterator(compact.end()));
            }
        }
        layouts.insert(layouts.end(),std::make_move_iterator(contractions.begin()),std::make_move_iterator(contractions.end()));
    }
    for (size_t i=0;i<pool.size();++i) {
        const auto& c=pool[i];
        submitted.insert(c.key);
        search_log("sa-placement width_cpp=",n7::width(layouts[i])/n7::pitch," od_breaks=",c.breaks,
                   " od_islands=",c.od_islands," common_gates=",c.common_gates," md_bridges=",c.md_bridges,
                   " signal_branches=",c.branches," fanout_cost=",c.fanout_cost,
                   " crossing_terminals=",c.crossing," cut_peak=",c.cut_peak," high_run=",c.high_run,
                   " route_inputs=",c.route_inputs," mandatory_double_mp=",c.double_mp);
    }
    return layouts;
}

std::optional<Placement> route_width_cohort(std::vector<std::vector<Placement>>& assignments,
                                            const PlacementFeedback& feedback) {
    std::map<int,std::vector<Placement>> widths;
    size_t ranks=0;
    for (const auto& layouts:assignments) ranks=std::max(ranks,layouts.size());
    // Interleave equal-width candidates by within-assignment rank so a long
    // list of electrical phases cannot monopolize the first wave of workers.
    for (size_t i=0;i<ranks;++i) for (auto& layouts:assignments) if (i<layouts.size()) {
        auto& p=layouts[i];
        widths[n7::width(p)].push_back(std::move(p));
    }
    assignments.clear();
    for (auto& [width,batch]:widths) {
        if ((feedback.cancelled && feedback.cancelled()) || Clock::now()>=feedback.deadline) break;
        search_log("route-width width_cpp=",width/n7::pitch," placements=",batch.size());
        if (feedback.try_route_batch) {
            if (auto accepted=feedback.try_route_batch(batch)) return accepted;
        } else for (auto& p:batch) {
            if ((feedback.cancelled && feedback.cancelled()) || Clock::now()>=feedback.deadline) break;
            if (feedback.try_route(p)) return std::move(p);
        }
    }
    return {};
}

}
