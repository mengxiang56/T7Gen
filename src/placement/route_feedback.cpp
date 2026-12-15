#include "placement/route_feedback.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "search_log.hpp"
#include <algorithm>
#include <cstdlib>
#include <map>
#include <string_view>
#include <tuple>

namespace stdgen::placement {
using Clock=std::chrono::steady_clock;
namespace {
const std::string& terminal(const Placed& d,int offset) {
    if (offset==1) return d.fet.gate;
    return (offset==0)==d.flipped ? d.fet.source : d.fet.drain;
}
struct Move {
    bool high;
    size_t first,last;
    bool reverse;
    int shift,score;
    bool exchange=false;
};
}
void trace_conflict(const RouteConflict& conflict,unsigned trial) {
    using Group=std::tuple<std::string,std::optional<size_t>,int,int>;
    struct Window {int left,right;bool sealed;std::set<std::string> owners;};
    std::map<Group,Window> windows;
    for (const auto& s:conflict.sites) {
        auto window=windows.try_emplace({s.net,s.group,s.track/12,s.layer},Window{s.col,s.col,s.sealed,{}}).first;
        auto& w=window->second;
        w.left=std::min(w.left,s.col);
        w.right=std::max(w.right,s.col);
        w.owners.insert(s.blockers.begin(),s.blockers.end());
    }
    for (const auto& [key,w]:windows) {
        const auto& [net,group,row,layer]=key;
        std::ostringstream owners;
        for (const auto& name:w.owners) owners<<name<<',';
        search_log("feedback-conflict trial=",trial," net=",net," group=",group ? std::to_string(*group) : "cut",
                   " row=",row," cols=[",w.left,",",w.right,"] layer=",layer," sealed=",w.sealed," owners=",owners.str());
    }
}

namespace {
struct Landings {
    std::map<std::string,size_t> groups;
    int sealed=0;
};
Landings landings(const RouteConflict& conflict) {
    Landings out;
    std::set<std::pair<std::string,size_t>> seen;
    for (const auto& s:conflict.sites) if (s.group && seen.emplace(s.net,*s.group).second) {
        ++out.groups[s.net];
        out.sealed+=s.sealed;
    }
    return out;
}
}

bool fewer_sealed_groups(const RouteConflict& prior,const RouteConflict& next) {
    if (!prior.missing || prior.missing!=next.missing) return false;
    const auto a=landings(prior),b=landings(next);
    return a.groups.size()==prior.missing && a.groups==b.groups && b.sealed<a.sealed;
}

void rank_repairs(const Cell& cell,const Config& cfg,std::vector<RepairCandidate>& options,
                  const std::vector<NetRoute>& forest,Clock::time_point end,const std::atomic<bool>* cancel,unsigned trial) {
    if (options.size()<2) return;
    // A local edit can invalidate an apparently unaffected tree through
    // a keepout or a mandatory cut. Replay on the actual destination grid.
    // Never discard an option on a partial estimate or on timeout.
    auto start=Clock::now();
    end=std::min(end,start+std::chrono::milliseconds(65));
    std::vector<std::pair<int,size_t>> ranks;
    for (size_t i=0;i<std::min<size_t>(options.size(),9) && Clock::now()<end;++i) {
        auto& option=options[i];
        if (cancel && cancel->load()) return;
        RouteConflict actual;
        n7::route_whole(cell,option.placement,cfg,0,end,nullptr,nullptr,nullptr,option.inputs,nullptr,
                        n7::RouteEffort::Replay,cancel,&actual,&forest);
        if (Clock::now()>=end || (!actual.missing && !actual.inherited)) break;
        const int sealed=landings(actual).sealed;
        ranks.emplace_back(option.demand.first+90*int(actual.missing)+45*sealed,i);
    }
    if (ranks.size()<2) return;
    std::sort(ranks.begin(),ranks.end());
    // Reserve one place near the front for the original demand ordering.
    const auto first=std::find_if(ranks.begin(),ranks.end(),[](auto rank){return rank.second==0;});
    if (first>ranks.begin()+1) std::rotate(ranks.begin()+1,first,first+1);
    std::vector<RepairCandidate> sorted;
    for (auto rank:ranks) sorted.push_back(std::move(options[rank.second]));
    std::move(sorted.begin(),sorted.end(),options.begin());
    search_log("feedback-replay trial=",trial," tested=",ranks.size()," first=",ranks.front().second,
               " seconds=",std::chrono::duration<double>(Clock::now()-start).count());
}
static std::vector<Placement> repair_contacts(const Placement& parent,const RouteConflict& conflict,Clock::time_point end) {
    if (conflict.sites.empty() || !parent.fixed_cpo.empty()) return {};
    std::set<std::pair<int,int>> sites;
    for (const auto& s:conflict.sites) {
        const int row=s.track/12;
        for (int col=std::max(2,(s.col-2)&~1);col<=std::min(parent.width-2,s.col+2);col+=2)
            sites.emplace(row,col);
    }
    std::vector<Placement> result;
    for (auto [row,col]:sites) {
        if (Clock::now()>=end) break;
        auto view=n7::row_view(parent,row);
        if (view.md_bridge==col) continue;
        view.md_bridge=-1;
        n7::select_signal_bridge(view,col);
        if (view.md_bridge!=col) continue;
        auto lower=n7::stripe(view.n);
        const auto& owner=lower.at(view.bridge_source_n);
        bool relevant=std::any_of(conflict.sites.begin(),conflict.sites.end(),[&](const ConflictSite& s){
            return s.track/12==row && (s.net==owner ||
                std::find(s.blockers.begin(),s.blockers.end(),owner)!=s.blockers.end());
        });
        if (!relevant) continue;
        auto p=parent;
        p.plan_contacts=true;
        p.signal_bridge_row=row;
        p.md_bridge=col;
        result.push_back(std::move(p));
    }
    return result;
}
static std::vector<Placement> enumerate_repairs(const Placement& parent,const RouteConflict& conflict,
                                                size_t limit,Clock::time_point end,bool paired) {
    if (!limit || conflict.sites.empty()) return {};
    // Score removal of an implicated terminal from a contested column.
    // A free landing still identifies a branch endpoint when the obstruction
    // is farther along its path. Accumulate weights independently of net IDs.
    using Site=std::tuple<int,int,std::string>;
    std::map<Site,int> pressure;
    std::set<std::string> open;
    std::map<std::tuple<bool,int,int>,std::string> faces;
    for (auto band:{&parent.n,&parent.p}) for (const auto& d:*band)
        for (int t=0;t<3;++t) faces[{d.fet.pmos,d.row,d.x+t}]=terminal(d,t);
    for (const auto& s:conflict.sites) {
        open.insert(s.net);
        int weight=s.weight ? s.weight : s.sealed ? 12 : s.blockers.empty() ? 1 : 5;
        for (int dx=-1;dx<=1;++dx) {
            auto add=[&](const std::string& net,int value) {
                auto& cost=pressure[{s.track/12,s.col+dx,net}];
                cost=std::max(cost,dx==0 ? value : value/2);
            };
            add(s.net,weight);
            for (const auto& b:s.blockers) add(b,weight+1);
        }
    }
    auto cost=[&](bool high,int row,int x,const std::string& net) {
        auto it=pressure.find({row,x,net});
        int score=it==pressure.end()?0:it->second;
        if (open.count(net)) {
            auto shared=[&](bool band,int r){
                auto other=faces.find({band,r,x});
                return other!=faces.end() && other->second==net;
            };
            // A common permutation preserves the PO shared across N and P.
            // Do not penalize it as two separate breaks against stale faces.
            if (!paired && shared(!high,row)) score-=x%2 ? 12 : 3;
            int facing=row+((high!=(row%2!=0)) ? 1 : -1);
            if (shared(high,facing)) score-=8;
        }
        return score;
    };
    Placement base=parent;
    auto by_site=[](const Placed& a,const Placed& b){return std::tie(a.row,a.x)<std::tie(b.row,b.x);};
    struct Edit {Move primary;std::optional<Move> partner;int score;};
    std::vector<Edit> moves;
    using Interval=std::tuple<int,int,int,int,bool,bool,int>;
    std::map<Interval,Move> lower;
    for (bool high:{false,true}) {
        auto& band=high ? base.p:base.n;
        std::sort(band.begin(),band.end(),by_site);
        auto record=[&](const Move& move) {
            if (!paired) {
                if (move.score>0) moves.push_back({move,{},move.score});
                return;
            }
            // The diffusion tests on *both* bands must succeed before we
            // transfer slack or reverse a common interval. An exchange only
            // moves gates, so its source/drain orientation can differ by band.
            const auto& a=band[move.first];
            const auto& b=band[move.last];
            Interval key{a.row,a.x,b.row,b.x,move.exchange,!move.exchange && move.reverse,move.shift};
            if (!high) lower.emplace(key,move);
            else if (auto it=lower.find(key);it!=lower.end()) {
                int score=move.score+it->second.score;
                if (score>0) moves.push_back({it->second,move,score});
            }
        };
        for (size_t first=0;first<band.size() && Clock::now()<end;++first) {
            const auto& a=band[first];
            // Interchange two gates on electrically equivalent diffusion
            // faces. This can join an open gate to its facing PO without
            // breaking either diffusion trail.
            for (size_t j=first+1;j<band.size();++j) {
                const auto& b=band[j];
                if (b.row>a.row+1) break;
                if (std::abs(a.x-b.x)>12 || a.fet.gate==b.fet.gate) continue;
                bool reverse=terminal(a,0)!=terminal(b,0);
                if (terminal(a,0)!=terminal(b,reverse?2:0) || terminal(a,2)!=terminal(b,reverse?0:2)) continue;
                int score=cost(high,a.row,a.x+1,a.fet.gate)+cost(high,b.row,b.x+1,b.fet.gate)
                         -cost(high,a.row,a.x+1,b.fet.gate)-cost(high,b.row,b.x+1,a.fet.gate);
                record({high,first,j,reverse,0,score,true});
            }
            for (size_t last=first;last<band.size();++last) {
                const auto& b=band[last];
                if (b.row!=a.row || b.x-a.x>(paired ? 24 : 16)) break;
                const auto prev=first && band[first-1].row==a.row ? &band[first-1]:nullptr;
                const auto next=last+1<band.size() && band[last+1].row==a.row ? &band[last+1]:nullptr;
                auto propose=[&](bool reverse,int shift) {
                    const int left=a.x+shift,right=b.x+shift+2;
                    if (left<0 || right>base.width || (prev && left<prev->x+2) || (next && right>next->x)) return;
                    if (prev && left==prev->x+2 && terminal(*prev,2)!=terminal(reverse?b:a,reverse?2:0)) return;
                    if (next && right==next->x && terminal(*next,0)!=terminal(reverse?a:b,reverse?0:2)) return;
                    int score=0;
                    for (size_t j=first;j<=last;++j) {
                        const auto& d=band[j];
                        const int dest=(reverse ? a.x+b.x-d.x : d.x)+shift;
                        for (int t=0;t<3;++t) {
                            const auto& net=terminal(d,t);
                            score+=cost(high,a.row,d.x+t,net)-cost(high,a.row,dest+(reverse?2-t:t),net);
                        }
                    }
                    record({high,first,last,reverse,shift,score});
                };
                propose(true,0);
                // Transfer slack across a short interval. The outer faces may
                // rejoin at the destination only on equal diffusion terminals.
                for (int shift:{-4,-2,2,4}) {
                    propose(false,shift);
                    if (paired) propose(true,shift);
                }
            }
        }
    }
    std::stable_sort(moves.begin(),moves.end(),[](const Edit& a,const Edit& b) {
        if (a.score!=b.score) return a.score>b.score;
        return a.primary.last-a.primary.first<b.primary.last-b.primary.first;
    });
    auto apply=[](Placement& changed,const Move& m) {
        auto& band=m.high ? changed.p:changed.n;
        if (m.exchange) {
            auto& a=band[m.first];
            auto& b=band[m.last];
            std::swap(a.fet,b.fet);
            std::swap(a.flipped,b.flipped);
            if (m.reverse) {a.flipped=!a.flipped;b.flipped=!b.flipped;}
        } else {
            const int axis=band[m.first].x+band[m.last].x;
            for (size_t i=m.first;i<=m.last;++i) {
                auto& d=band[i];
                if (m.reverse) {d.x=axis-d.x; d.flipped=!d.flipped;}
                d.x+=m.shift;
            }
            if (m.reverse) std::reverse(band.begin()+m.first,band.begin()+m.last+1);
        }
    };
    std::vector<Placement> result;
    for (const auto& edit:moves) {
        auto changed=base;
        apply(changed,edit.primary);
        if (edit.partner) apply(changed,*edit.partner);
        result.push_back(std::move(changed));
        if (result.size()==limit) break;
    }
    return result;
}
std::vector<Placement> repair_placements(const Placement& parent,const RouteConflict& conflict,size_t limit,Clock::time_point end) {
    return enumerate_repairs(parent,conflict,limit,end,false);
}
}

namespace stdgen {
std::vector<placement::RepairCandidate> PlacementFeedback::repair_candidates(const Cell& cell,const Config& cfg,
        const Placement& parent,const placement::RouteConflict& conflict,const std::vector<NetRoute>& forest,
        std::chrono::steady_clock::time_point end) const {
    using namespace placement;
    end=std::min(end,deadline);
    std::vector<RepairCandidate> options;
    if (!cfg.fixed_devices.empty() || conflict.sites.empty() || (cancelled && cancelled())) return options;
    auto changes=repair_contacts(parent,conflict,end);
    auto moves=repair_placements(parent,conflict,24,end);
    changes.insert(changes.end(),std::make_move_iterator(moves.begin()),std::make_move_iterator(moves.end()));
    auto screen=[&](std::vector<Placement> proposals,std::vector<RepairCandidate>& pool) {
        for (auto& p:proposals) {
            if (Clock::now()>=end || (cancelled && cancelled())) break;
            bool legal=true;
            for (int r=0;r<cfg.rows && legal;++r) {
                auto row=n7::row_view(p,r);
                n7::RowGeometry geometry;
                n7::draw(geometry,row,{});
                std::string reason;
                legal=n7::budget_od(geometry,row,reason);
            }
            if (!legal) continue;
            bool rejected=false;
            auto inputs=n7::prepare_row_route(cell,p,cfg,rejected);
            if (inputs) {
                const auto score=n7::repair_demand(*inputs,forest);
                pool.push_back({std::move(p),std::move(inputs),score});
            }
        }
        std::stable_sort(pool.begin(),pool.end(),[](const auto& a,const auto& b){return a.demand<b.demand;});
    };
    screen(std::move(changes),options);
    const auto flag=std::getenv("STDGEN_JOINT_FEEDBACK");
    if ((flag && std::string_view(flag)=="0") || !parent.fixed_cpo.empty() ||
        Clock::now()>=end || (cancelled && cancelled())) return options;
    std::vector<RepairCandidate> joint;
    screen(enumerate_repairs(parent,conflict,16,end,true),joint);
    // Reserve two of every three slots for the original strategy. Put a
    // paired edit second so it is still tried on a tight local deadline.
    for (size_t i=0;i<joint.size();++i)
        options.insert(options.begin()+std::min(3*i+1,options.size()),std::move(joint[i]));
    return options;
}
}
