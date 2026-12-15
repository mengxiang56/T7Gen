#include "placement/row_trails.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/physical_tracks.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace stdgen::placement {
namespace {
// A private diffusion with exactly two terminals can disappear from the
// routing problem when its two transistors stay adjacent. Keep the original
// MOS identities and orientations even for electrically equivalent stacks.
struct Device { const Fet* fet; bool flip; };
using Chain=std::vector<Device>;
struct Stack {
    std::string left,right;
    std::vector<Chain> copies;
    size_t available;
};
using Banks=std::array<std::vector<Stack>,2>;

bool collect_stacks(const Cell& cell,int rows,Banks& banks) {
    std::set<std::string> boundary(cell.pins.begin(),cell.pins.end());
    std::map<std::string,std::vector<const Fet*>> incident;
    for (const auto& f:cell.devices) {
        boundary.insert(f.gate);
        incident[f.drain].push_back(&f);
        incident[f.source].push_back(&f);
    }
    auto internal=[&](const std::string& net) {
        const auto& v=incident.at(net);
        return !n7::rail(net) && !boundary.count(net) && v.size()==2 &&
               v[0]!=v[1] && v[0]->pmos==v[1]->pmos;
    };
    // Canonicalize the two traversal directions by endpoints and gate order.
    using Key=std::vector<std::string>;
    std::array<std::map<Key,std::vector<Chain>>,2> groups;
    std::set<const Fet*> used;
    for (const auto& [start,edges]:incident) {
        if (internal(start)) continue;
        for (auto f:edges) {
            if (used.count(f)) continue;
            Key key{start};
            Chain chain;
            auto net=start;
            do {
                if (!used.insert(f).second) return false;
                bool flip=f->source==net;
                chain.push_back({f,flip});
                key.push_back(f->gate);
                net=flip ? f->drain:f->source;
                if (!internal(net)) break;
                const auto& next=incident.at(net);
                f=next[0]==f ? next[1]:next[0];
            } while (true);
            key.push_back(net);
            Key reverse(key.rbegin(),key.rend());
            if (reverse<key) {
                key.swap(reverse);
                std::reverse(chain.begin(),chain.end());
                for (auto& d:chain) d.flip=!d.flip;
            }
            groups[f->pmos][key].push_back(std::move(chain));
        }
    }
    if (used.size()!=cell.devices.size()) return false; // isolated diffusion cycles
    bool repeated=false;
    for (int side:{0,1}) for (auto& [key,copies]:groups[side]) {
        if (copies.size()%rows) return false;
        repeated|=copies.size()>1 && key.size()>3;
        const size_t count=copies.size()/rows;
        banks[side].push_back({key.front(),key.back(),std::move(copies),count});
    }
    return repeated;
}

// A stack can start only at an exposed end. Once entered, traverse all
// private diffusions before branching again. Rows walk independent copies
// in phase, so facing common gates can use the same x coordinate.
struct Step {
    Stack* stack;
    size_t copy,offset;
    bool reverse;
    bool last() const {return offset+1==stack->copies.front().size();}
    Device device(int row=0) const {
        const auto& chain=stack->copies[copy+row];
        auto d=chain[reverse ? chain.size()-1-offset:offset];
        d.flip^=reverse;
        return d;
    }
};

using Path=std::vector<Step>;
std::vector<Step> continuations(std::vector<Stack>& bank,const Path& path,int rows) {
    std::vector<Step> options;
    const std::string* tail=nullptr;
    if (!path.empty()) {
        auto step=path.back();
        if (!step.last()) {++step.offset;return {step};}
        tail=step.reverse ? &step.stack->left:&step.stack->right;
    }
    for (auto& s:bank) if (s.available) {
        size_t copy=(s.available-1)*rows;
        if (!tail || *tail==s.left) options.push_back({&s,copy,0,false});
        if ((!tail || *tail==s.right) && (s.left!=s.right || s.copies.front().size()>1))
            options.push_back({&s,copy,0,true});
    }
    return options;
}

int span_cost(const Placement& p) {
    std::map<std::string,std::pair<int,int>> spans;
    for (auto side:{&p.n,&p.p}) for (const auto& d:*side) {
        int x=d.x;
        for (auto net:{d.flipped ? &d.fet.source:&d.fet.drain,&d.fet.gate,d.flipped ? &d.fet.drain:&d.fet.source}) {
            if (!n7::rail(*net)) {
                auto& span=spans.try_emplace(*net,x,x).first->second;
                span.second=std::max(span.second,x);
                span.first=std::min(span.first,x);
            }
            ++x;
        }
    }
    int total=0;
    for (const auto& item:spans) total+=item.second.second-item.second.first;
    return total;
}
}

std::vector<Placement> stack_trail_candidates(const Cell& cell,const Config& cfg,const PlacementFeedback& budget) {
    const int rows=cfg.rows;
    if (rows<=0 || cell.devices.empty() || cell.devices.size()%(2ULL*rows)) return {};
    const size_t sites=cell.devices.size()/(2ULL*rows);
    // Bound recursive depth as well as branching. The general producers
    // cover unbalanced rows, additional diffusion breaks and larger graphs.
    if (sites>64 || (cfg.fixed_width_nm && cfg.fixed_width_nm!=(int(sites)+2)*57)) return {};
    auto stopped=[&]{return Config::Clock::now()>=budget.deadline || (budget.cancelled && budget.cancelled());};
    Banks banks;
    if (stopped() || !collect_stacks(cell,rows,banks)) return {};
    std::map<std::string,int> surplus;
    for (const auto& f:cell.devices) surplus[f.gate]+=f.pmos ? -1:1;
    std::array<Path,2> paths;
    std::multimap<int,Placement> pool;
    size_t work=0;
    auto visit=[&](auto&& self)->void {
        if (paths[0].size()==sites) {
            Placement p{{},{},2*int(sites)};
            p.packed_rows=rows>1;
            p.from_row_trails=true;
            p.reported_width=p.width+1;
            for (int row=0;row<rows;++row) for (int side:{0,1}) {
                int x=0;
                for (auto step:paths[side]) {
                    auto d=step.device(row);
                    (side ? p.p:p.n).push_back({*d.fet,x,d.flip,row});
                    x+=2;
                }
            }
            auto cost=span_cost(p);
            pool.emplace(cost,std::move(p));
            return;
        }
        auto ns=continuations(banks[0],paths[0],rows);
        auto ps=continuations(banks[1],paths[1],rows);
        for (auto n:ns) for (auto p:ps) {
            if (++work>100000 || pool.size()>=512 || stopped()) return;
            const auto& a=n.device().fet->gate;
            const auto& b=p.device().fet->gate;
            // Split a gate only for an actual imbalance in N/P multiplicity.
            if (a!=b && (surplus[a]<rows || surplus[b]>-rows)) continue;
            surplus[a]-=rows;surplus[b]+=rows;
            if (!n.offset) --n.stack->available;
            if (!p.offset) --p.stack->available;
            paths[0].push_back(n);paths[1].push_back(p);
            self(self);
            paths[0].pop_back();paths[1].pop_back();
            if (!n.offset) ++n.stack->available;
            if (!p.offset) ++p.stack->available;
            surplus[a]+=rows;surplus[b]-=rows;
        }
    };
    visit(visit);
    std::multimap<std::pair<int,int>,Placement> ranked;
    for (auto& [cost,p]:pool) {
        if (stopped() || ranked.size()>=64) break;
        bool valid=true;
        for (int r=0;r<rows && valid;++r) {
            auto row=n7::row_view(p,r);
            n7::RowGeometry g;
            n7::draw(g,row,{});
            std::string reason;
            valid=n7::budget_od(g,row,reason) && n7::supply_gates_connected(row);
        }
        if (!valid) continue;
        int demand=0;
        if (rows>1) {
            auto contour=p;
            contour.plan_contacts=contour.extend_pode=true;
            bool rejected=false;
            auto inputs=n7::prepare_row_route(cell,contour,cfg,rejected);
            if (!inputs) continue;
            demand=n7::contact_demand(*inputs);
        }
        ranked.emplace(std::make_pair(demand,cost),std::move(p));
    }
    std::vector<Placement> result;
    for (auto& entry:ranked) result.push_back(std::move(entry.second));
    return result;
}
}
