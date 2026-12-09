#include "placement/sa_global.hpp"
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
    int width;
    std::array<std::array<int,2>,2> faces{};
    std::array<std::vector<Device>,2> bands;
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
    explicit Circuit(const BlockAlternatives& alternatives) {
        for (const auto& choices:alternatives) {
            auto& profiles=blocks.emplace_back();
            for (const auto& p:choices) {
                Profile profile{p.width,{},{}};
                for (int side:{0,1}) for (const auto& d:side ? p.p : p.n) {
                    const auto& f=d.fet;
                    Device device{d.x,{net_id(d.flipped ? f.source:f.drain),net_id(f.gate),
                                       net_id(d.flipped ? f.drain:f.source)}};
                    if (!d.x) profile.faces[0][side]=device.pins[0];
                    if (d.x+2==p.width) profile.faces[1][side]=device.pins[2];
                    profile.bands[side].push_back(device);
                }
                profiles.push_back(std::move(profile));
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
    int end=0, breaks=0, peak=0, run=0;
};

PackedRow pack(const Circuit& circuit,const Row& row) {
    PackedRow out;
    out.nets.resize(circuit.signal.size());
    int origin=row.shift;
    std::array<int,2> previous{};
    for (const auto& block:row.order) {
        const auto& profile=circuit.blocks[block.id][block.candidate];
        // In block_spacing an immediate non-joined neighbour has no merge
        // on its facing end: its gap is +4. The +2 separated case is behind
        // a joined neighbour, whose extent already occupies at least +2.
        if (!out.origins.empty() && previous!=profile.faces[block.flipped]) origin+=4;
        out.origins.push_back(origin);
        previous=profile.faces[!block.flipped];
        for (int side:{0,1}) {
            out.gates[side].resize((origin+profile.width)/2);
            out.diffusions[side].resize((origin+profile.width)/2+1);
            const auto& band=profile.bands[side];
            for (size_t i=0;i<band.size();++i) {
                const auto& d=band[block.flipped ? band.size()-1-i : i];
                int x=origin+(block.flipped ? profile.width-d.x-2 : d.x);
                auto& extent=out.extents[side];
                out.breaks+=extent.count && extent.last!=x;
                extent.add(x);
                extent.add(x+2);
                out.gates[side][x/2]=d.pins[1];
                for (int k:{0,1,2}) {
                    int net=d.pins[block.flipped ? 2-k:k];
                    if (k!=1) out.diffusions[side][(x+k)/2]=net;
                    // A shared N/P gate already forms one local PO terminal.
                    // Count its demand once before joining domains at row seams.
                    if (side && k==1 && out.gates[0][x/2]==net) continue;
                    if (circuit.signal[net]) out.nets[net].add(x+k);
                }
            }
        }
        origin+=profile.width;
    }
    out.end=origin;
    std::vector<int> delta(origin/2+2);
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
    int bridges=0, width=0, violations=0, breaks=0, common=0, crossing=0, peak=0, run=0;
    long long hpwl=0;
    long long cost() const {
        return 800LL*violations+24LL*width+20LL*breaks-8LL*(common+bridges)+
               6LL*crossing+12LL*std::max(0,peak-4)+4LL*run+hpwl;
    }
};

Score evaluate(const Circuit& circuit,const std::vector<PackedRow>& rows,int fixed_width) {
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
        s.peak=std::max(s.peak,row.peak);
        s.run=std::max(s.run,row.run);
        for (int side:{0,1}) {
            const auto& band=row.extents[side];
            if (!n7::right_fill_reachable(band.last,row.extents[1-side].last,s.width)) ++s.violations;
        }
        const auto& a=row.extents[0]; const auto& b=row.extents[1];
        // At a boundary the two bands either close directly or leave space
        // for an uncontacted FILL3. Check the actual filler chain on finalists.
        if ((a.first!=0 || b.first!=0) && std::min(a.first,b.first)<6) ++s.violations;
        if ((a.last!=s.width || b.last!=s.width) && std::max(a.last,b.last)>s.width-6) ++s.violations;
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
            if (net && net==owner(below)) {++s.common; ++merged[net];}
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
        s.crossing+=std::max(0,total-most-merged[net]);
        // A row pitch is about eight horizontal half-CPP columns.
        s.hpwl+=hi-lo+8LL*(last_row-first_row);
    }
    return s;
}

PackingKey signature(const std::vector<Row>& state,const std::vector<PackedRow>& packed,int width) {
    PackingKey key,mirror;
    for (size_t r=0;r<state.size();++r) {
        const auto& row=state[r];
        key.push_back(row.order.size()); mirror.push_back(row.order.size());
        key.push_back(row.shift); mirror.push_back(width-packed[r].end);
        for (size_t i=0;i<row.order.size();++i) {
            const auto& a=row.order[i]; const auto& b=row.order[row.order.size()-1-i];
            key.insert(key.end(),{a.id,a.candidate,int(a.flipped)});
            mirror.insert(mirror.end(),{b.id,b.candidate,int(!b.flipped)});
        }
    }
    return std::min(key,mirror);
}

Placement materialize(const BlockAlternatives& alternatives,const std::vector<Row>& rows,
                      const std::vector<PackedRow>& packed,int width) {
    Placement out{{},{},width};
    out.reported_width=width+1;
    out.packed_rows=true;
    for (size_t r=0;r<rows.size();++r) for (size_t i=0;i<rows[r].order.size();++i) {
        const auto& b=rows[r].order[i];
        const auto& p=alternatives[b.id][b.candidate];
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

int printed_islands(const Placement& p,int rows) {
    int count=0;
    for (int r=0;r<rows;++r) {
        auto band=n7::row_view(p,r);
        n7::RowGeometry g;
        n7::draw(g,band,{});
        std::string failure;
        if (!n7::budget_od(g,band,failure)) return -1;
        count+=std::count_if(g.boxes.begin(),g.boxes.end(),[](const auto& b) {
            return b.layer==6 && b.mask==0;
        });
    }
    return count;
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
        unsigned seed,unsigned quota,const std::set<PackingKey>& submitted) {
    if (Clock::now()>=feedback.deadline) return {};
    const Circuit circuit(alternatives);
    std::vector<Row> initial(cfg.rows);
    for (size_t i=0;i<rows.size();++i) initial.at(rows[i]).order.push_back({int(i)});
    const int fixed=cfg.fixed_width_nm ? 2*(cfg.fixed_width_nm/57-2):-1;
    std::mt19937 rng(seed);
    const size_t capacity=std::max(8u,quota*3);
    using Rank=std::pair<long long,PackingKey>;
    std::map<Rank,PackedCandidate> pool;
    auto collect=[&](const auto& state,const auto& packed,const Score& s) {
        if (s.violations || (pool.size()==capacity && s.cost()>pool.rbegin()->first.first)) return;
        auto key=signature(state,packed,s.width);
        Rank rank{s.cost(),key};
        if (submitted.count(key) || pool.count(rank)) return;
        auto p=materialize(alternatives,state,packed,s.width);
        int islands=printed_islands(p,cfg.rows);
        if (islands<0) return;
        pool.emplace(std::move(rank),PackedCandidate{std::move(p),std::move(key),s.breaks,islands,s.common,s.bridges,
                     s.crossing,s.peak,s.run,false,false});
        if (pool.size()>capacity) pool.erase(std::prev(pool.end()));
    };
    // Fixed work per restart makes the archive independent of machine speed.
    // An expired caller deadline cancels the batch, never emits a partial ranking.
    const size_t work_per_move=cell.devices.size()+circuit.signal.size()*cfg.rows;
    const int steps=std::min(std::clamp(int(rows.size())*300,2400,8000),
                             int(std::max<size_t>(64,4000000/std::max<size_t>(1,work_per_move))));
    for (int restart=0;restart<4;++restart) {
        auto state=initial;
        std::vector<PackedRow> packed;
        for (auto& r:state) {
            if (restart) std::shuffle(r.order.begin(),r.order.end(),rng);
            packed.push_back(pack(circuit,r));
        }
        auto current=evaluate(circuit,packed,fixed);
        collect(state,packed,current);
        for (int i=0;i<steps;++i) {
            if (!(i%32) && Clock::now()>=feedback.deadline) return {};
            size_t r=rng()%state.size();
            const unsigned kind=rng()%(state.size()>1 ? 6 : 5);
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
            auto score=evaluate(circuit,packed,fixed);
            collect(state,packed,score);
            const double t=std::exp(-5.0*i/steps)*500;
            const auto delta=score.cost()-current.cost();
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
    std::vector<PackedCandidate> result;
    for (auto& entry:pool) {
        if (Clock::now()>=feedback.deadline) return {};
        auto& c=entry.second;
        c.route_inputs=bool(n7::prepare_row_route(cell,c.layout,cfg,c.double_mp));
        result.push_back(std::move(c));
    }
    std::stable_sort(result.begin(),result.end(),[](const auto& a,const auto& b) {
        auto rank=[](const auto& c) {
            return std::make_tuple(!c.route_inputs,c.double_mp,c.layout.width,c.od_islands,
                                   -(c.common_gates+c.md_bridges),c.cut_peak,c.high_run);
        };
        return rank(a)<rank(b);
    });
    if (result.size()>quota) result.resize(quota);
    return result;
}
std::optional<Placement> route_sa(const Cell& cell,const BlockAlternatives& alternatives,
        const std::vector<int>& rows,const Config& cfg,const PlacementFeedback& feedback,
        unsigned order_limit,std::set<PackingKey>& submitted) {
    unsigned seed=1;
    if (auto env=std::getenv("STDGEN_SEED")) seed=std::stoul(env);
    if (submitted.size()>=order_limit) return std::nullopt;
    unsigned quota=order_limit-submitted.size();
    auto pool=sa_candidates(cell,alternatives,rows,cfg,feedback,seed+submitted.size(),quota,submitted);
    if (Clock::now()>=feedback.deadline) throw std::runtime_error("SA block placement deadline expired");
    std::cout<<"sa-pool candidates="<<pool.size()<<" quota="<<quota<<std::endl;
    for (const auto& c:pool) {
        if (Clock::now()>=feedback.deadline) break;
        submitted.insert(c.key);
        std::cout<<"sa-placement width_cpp="<<n7::width(c.layout)/n7::pitch
                 <<" od_breaks="<<c.breaks<<" od_islands="<<c.od_islands<<" common_gates="<<c.common_gates
                 <<" md_bridges="<<c.md_bridges<<" crossing_terminals="<<c.crossing<<" cut_peak="<<c.cut_peak
                 <<" high_run="<<c.high_run<<" route_inputs="<<c.route_inputs
                 <<" mandatory_double_mp="<<c.double_mp<<std::endl;
        if (feedback.try_route(c.layout)) return c.layout;
    }
    return std::nullopt;
}

}
