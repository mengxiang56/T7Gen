#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/diffusion_seams.hpp"
#include "placement/single_row_orders.hpp"
#include "placement/row_trails.hpp"
#include "tech/tsmc7/islands.hpp"
#include "tech/tsmc7/layout.hpp"

#include <numeric>

#include <algorithm>
#include <map>
#include <random>

namespace stdgen::placement {
namespace {
struct Finger {int index,left,gate,right; bool flipped,strapped;};
using Trail=std::vector<Finger>;
const Finger gap{-1,0,0,0,false,false};

// One vacancy between active gates cannot hold the two boundary PODEs.
// Enumerate each polarity separately so an unpaired finger can use a gap in
// the opposite diffusion, including at the two edges.
std::vector<Trail> trails(const std::vector<Finger>& devices,int slots,Config::Clock::time_point deadline) {
    std::vector<Trail> result;
    if (int(devices.size())>slots) return result;
    std::vector<bool> used(devices.size());
    Trail trail;
    int nodes=0;
    std::mt19937 rng(1);
    auto walk=[&](auto&& self,int remaining,int last,int tail)->void {
        if (Config::Clock::now()>=deadline || ++nodes>160000 || result.size()>=2048) return;
        int x=trail.size();
        if (x==slots) {
            result.push_back(trail);
            return;
        }
        std::vector<Finger> choices;
        if (slots-x>remaining) choices.push_back(gap);
        if (x!=last+2) for (size_t i=0;i<devices.size();++i) if (!used[i]) {
            auto s=devices[i];
            for (int flip=0;flip<=int(s.left!=s.right);++flip) {
                if (flip) {std::swap(s.left,s.right);s.flipped=true;}
                if (x==last+1 && tail!=s.left) continue;
                if (std::none_of(choices.begin(),choices.end(),[&](auto h){
                    return h.left==s.left && h.right==s.right && h.gate==s.gate;
                })) choices.push_back(s);
            }
        }
        std::shuffle(choices.begin(),choices.end(),rng);
        for (auto s:choices) {
            trail.push_back(s);
            if (s.index<0) self(self,remaining,last,tail);
            else {
                used[s.index]=true;
                self(self,remaining-1,x,s.right);
                used[s.index]=false;
            }
            trail.pop_back();
            if (nodes>=160000 || result.size()>=2048) break;
        }
    };
    walk(walk,devices.size(),-3,0);
    return result;
}

std::vector<Placement> single_row_orders(const Cell& cell,int sites,Config::Clock::time_point deadline) {
    std::array<std::vector<Finger>,2> bands;
    std::array<std::vector<const Fet*>,2> devices;
    std::map<std::string,int> ids;
    auto id=[&](const std::string& name){return ids.emplace(name,ids.size()+1).first->second;};
    for (const auto& f:cell.devices) {
        auto& band=bands[f.pmos];
        band.push_back({int(band.size()),id(f.drain),id(f.gate),id(f.source),false,n7::local_short(f)});
        devices[f.pmos].push_back(&f);
    }
    int slots=sites-2;
    auto lower=trails(bands[0],slots,deadline),upper=trails(bands[1],slots,deadline);
    std::vector<Placement> result;
    for (const auto& n:lower) for (const auto& p:upper) {
        if (Config::Clock::now()>=deadline) return result;
        bool fits=true;
        for (int x=0;x<slots && fits;++x)
            fits=!n[x].gate || !p[x].gate || n[x].gate==p[x].gate || n[x].strapped || p[x].strapped;
        if (!fits) continue;
        Placement candidate{{},{},2*slots};
        for (int r:{0,1}) for (int x=0;x<slots;++x) {
            const auto& f=(r ? p : n)[x];
            if (f.index>=0) (r ? candidate.p : candidate.n).push_back({*devices[r][f.index],2*x,f.flipped});
        }
        if (!n7::long_od_gaps(candidate) && n7::supply_gates_connected(candidate))
            result.push_back(std::move(candidate));
        if (result.size()==512) return result;
    }
    return result;
}

}

// One vacant gate leaves two OD polygons overlapping on the same PODE.
// Open a 49 nm diffusion break, preserving both rails' column ordering.
// If the cut also splits shared diffusion in the other band, that band
// needs two vacant gates too.
void separate_pode_ends(Placement& p) {
    std::array<std::set<int>,2> gates;
    std::set<int> cuts;
    for (const auto* band:{&p.n,&p.p}) {
        auto& positions=gates[band==&p.p];
        for (const auto& d:*band) positions.insert(d.x);
        for (int x:positions) if (positions.count(x-4) && !positions.count(x-2)) cuts.insert(x);
    }
    // Work from the right. Previously opened breaks stay open, and the
    // unshifted coordinates below each cut are still valid.
    for (auto it=cuts.rbegin();it!=cuts.rend();++it) {
        int cut=*it;
        int extra=2;
        for (const auto& band:gates) if (band.count(cut-2) && band.count(cut)) extra=4;
        for (auto* band:{&p.n,&p.p}) for (auto& d:*band) if (d.x>=cut) d.x+=extra;
        p.width+=extra;
    }
}

std::vector<Placement> single_row_portfolio(const Cell& cell,const Placement& packed,const std::vector<Placement>& blocks,const PlacementFeedback* feedback) {
    std::vector<Placement> bases{packed};
    auto deadline=feedback ? feedback->deadline : Config::Clock::time_point::max();
    auto islands=n7::island_orders(cell,true,deadline);
    bases.insert(bases.end(),std::make_move_iterator(islands.begin()),std::make_move_iterator(islands.end()));
    const int lower=n7::diffusion_lower_bound(cell)/n7::pitch;
    // For small logic cores, also align independently broken diffusion trails.
    if (std::max(packed.n.size(),packed.p.size())<=12) {
        for (int w=lower;w<=lower+3;++w) {
            auto trails=single_row_orders(cell,w,deadline);
            bases.insert(bases.end(),std::make_move_iterator(trails.begin()),std::make_move_iterator(trails.end()));
        }
    }
    // Hold each solved electrical block intact while moving its two faces.
    // The DP optimum is only one wirelength tie. Shorter interstage spans
    // can compete with the MD and M1 access at exactly the same footprint.
    std::vector<int> order(blocks.size());
    std::iota(order.begin(),order.end(),0);
    using Ends=std::array<std::string,2>;
    std::vector<std::array<Ends,2>> edges(blocks.size());
    for (size_t i=0;i<blocks.size();++i) for (int r:{0,1}) {
        auto stripe=n7::stripe(r ? blocks[i].p:blocks[i].n);
        edges[i][0][r]=stripe[0];edges[i][1][r]=stripe[blocks[i].width];
    }
    std::mt19937 rng(1);
    // Bound retained finger records for large fused cells.
    int samples=std::min<size_t>(1024,20000/cell.devices.size()+1);
    auto stitched=n7::compact_diffusion_seams(packed,1,false);
    for (int sample=0;sample<samples && Config::Clock::now()<deadline;++sample) {
        std::shuffle(order.begin(),order.end(),rng);
        Placement placed{},compact{};
        Ends tail;
        bool distinct=false;
        for (int b:order) {
            bool flip=rng()%2;
            n7::append_block(compact,blocks[b],flip);
            n7::append_block(placed,blocks[b],flip,placed.width && tail!=edges[b][flip] ? 4:0);
            distinct|=compact.width!=placed.width;
            tail=edges[b][!flip];
        }
        if (distinct) stitched.push_back(std::move(compact));
        bases.push_back(std::move(placed));
    }
    // Split a shared diffusion to open two PODE sites, or grow an existing
    // break by one site. Rescore the resulting contact groups after splitting.
    const size_t seeds=bases.size();
    for (int i=0;i<2*samples && Config::Clock::now()<deadline;++i) {
        auto p=bases[rng()%seeds];
        for (unsigned n=1+rng()%3;n;--n) {
            int cut=2*(rng()%(p.width/2+1));
            bool shared=false;
            for (const auto* band:{&p.n,&p.p}) {
                bool left=false,right=false;
                for (const auto& d:*band) {left|=d.x==cut-2;right|=d.x==cut;}
                shared|=left && right;
            }
            int extra=shared ? 4:2;
            for (auto* band:{&p.n,&p.p}) for (auto& d:*band) if (d.x>=cut) d.x+=extra;
            p.width+=extra;
        }
        if (!n7::long_od_gaps(p)) bases.push_back(std::move(p));
    }
    Config config;
    config.rows=1;
    auto trails=row_trail_candidates(cell,config,feedback);
    bases.insert(bases.end(),std::make_move_iterator(trails.begin()),std::make_move_iterator(trails.end()));
    bases.insert(bases.end(),std::make_move_iterator(stitched.begin()),std::make_move_iterator(stitched.end()));
    for (auto& p:bases) separate_pode_ends(p);
    return bases;
}
}
