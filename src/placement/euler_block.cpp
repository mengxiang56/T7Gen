#include "placement/euler_block.hpp"
#include "placement/placement_internal.hpp"
#include "tech/tsmc7/block_contacts.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "search_log.hpp"
#include <algorithm>
#include <map>
#include <tuple>

namespace stdgen::placement {
namespace {
using Clock=std::chrono::steady_clock;
struct Edge {
    const Fet* fet;
    int gate,drain,source;
    int previous; // previous interchangeable finger in this band
};
struct Step {int edge,left,right; bool flipped;};
constexpr Step idle{-1,-1,-1,false};
struct Site {
    Step step;
    int x;
    bool operator==(const Site& other) const {
        return x==other.x && step.edge==other.step.edge && step.flipped==other.step.flipped;
    }
};
using Bands=std::array<std::vector<Site>,2>;
// Width, split columns, breaks, negative shared gates, negative full supply
// faces, negative individual supply ends, and signal span (in that order).
using Score=std::array<int,7>;
using Face=std::array<int,5>; // width and both diffusion ends of both bands
constexpr size_t pool_limit=128;
constexpr size_t candidates_per_face=4;
struct Candidate {Face face; Bands bands;};

class EulerSearch {
    std::array<std::vector<Edge>,2> edges;
    std::array<std::vector<bool>,2> used;
    Bands bands;
    std::vector<bool> signal;
    std::array<int,2> rail;
    std::vector<std::array<int,2>> gates_left;
    std::multimap<Score,Candidate> pool;
    std::map<Face,unsigned> per_face;
    size_t nodes=0;
    int previous_width=-1,width_limit=0;
    bool split_gates=false;
    Clock::time_point deadline;
    const PlacementFeedback* feedback;
    bool cancelled() const {return feedback && feedback->cancelled && feedback->cancelled();}

    std::vector<Step> steps(int side) const {
        std::vector<Step> options;
        for (size_t i=0;i<edges[side].size();++i) {
            const auto& e=edges[side][i];
            if (used[side][i] || (e.previous>=0 && !used[side][e.previous])) continue;
            options.push_back({int(i),e.drain,e.source,false});
            if (e.source!=e.drain) options.push_back({int(i),e.source,e.drain,true});
        }
        options.push_back(idle);
        return options;
    }

    int earliest(int side,const Step& step) const {
        if (step.edge<0 || bands[side].empty()) return 0;
        const auto& last=bands[side].back();
        return last.x+(last.step.right==step.left ? 2 : 6);
    }

    void remember(int width,int breaks,int shared,int splits) {
        Score score{width,splits,breaks,-shared,0,0,0};
        Face face{width,-1,-1,-1,-1};
        for (int s:{0,1}) {
            const auto& band=bands[s];
            if (band.empty()) continue;
            if (!band.front().x) face[1+2*s]=band.front().step.left;
            if (band.back().x+2==width) face[2+2*s]=band.back().step.right;
        }
        for (int end:{0,1}) {
            const bool n=face[1+end]==rail[0],p=face[3+end]==rail[1];
            score[4]-=(n && p);
            score[5]-=int(n)+int(p);
        }
        if (pool.size()==pool_limit && score>pool.rbegin()->first) return;
        std::vector<std::pair<int,int>> spans(signal.size(),{width,0});
        for (int s:{0,1}) {
            for (const auto& site:bands[s]) {
                int x=site.x;
                for (auto net:{site.step.left,edges[s][site.step.edge].gate,site.step.right}) {
                    auto& span=spans[net];
                    span.first=std::min(span.first,x);
                    span.second=std::max(span.second,x);
                    ++x;
                }
            }
        }
        for (size_t i=0;i<signal.size();++i)
            if (signal[i]) score[6]+=std::max(0,spans[i].second-spans[i].first);

        // Shared-only and split-gate passes may visit the same layout.
        const auto range=pool.equal_range(score);
        for (auto it=range.first;it!=range.second;++it)
            if (it->second.face==face && it->second.bands==bands) return;

        // Keep internal alternatives as a face's best layout can fail MD/CM0.
        auto victim=pool.end();
        if (per_face.count(face) && per_face.at(face)>=candidates_per_face) {
            auto last=std::find_if(pool.rbegin(),pool.rend(),[&](const auto& c){return c.second.face==face;});
            victim=std::prev(last.base());
        } else if (pool.size()==pool_limit) victim=std::prev(pool.end());
        if (victim!=pool.end()) {
            if (victim->first<=score) return;
            const auto old=victim->second.face;
            if (!--per_face[old]) per_face.erase(old);
            pool.erase(victim);
        }
        pool.emplace(score,Candidate{face,bands});
        ++per_face[face];
    }

    void dfs(int next,int breaks,int shared,int splits,size_t quota,int depth) {
        if (nodes>=quota || Clock::now()>=deadline || cancelled()) return;
        ++nodes;
        int remaining=std::max(edges[0].size()-bands[0].size(),edges[1].size()-bands[1].size());
        if (!split_gates) {
            remaining=0;
            for (auto count:gates_left) remaining+=std::max(count[0],count[1]);
        }
        if (!remaining) {
            if (previous_width<next && next<=width_limit) remember(next,breaks,shared,splits);
            return;
        }
        if (next+2*remaining>width_limit || (pool.size()==pool_limit && next+2*remaining>pool.rbegin()->first[0])) return;

        struct Move {std::array<Step,2> pair;int x,breaks,shared,split,supply_start;};
        std::vector<Move> moves;
        auto nsteps=steps(0),psteps=steps(1);
        for (const auto& n:nsteps) for (const auto& p:psteps) {
            const bool paired=n.edge>=0 && p.edge>=0;
            if (n.edge<0 && p.edge<0) continue;
            const bool shared_gate=paired && edges[0][n.edge].gate==edges[1][p.edge].gate;
            if (paired && !shared_gate && (!split_gates ||
                !signal[edges[0][n.edge].gate] || !signal[edges[1][p.edge].gate])) continue;
            Move m{{n,p},std::max({next,earliest(0,n),earliest(1,p)}),0,shared_gate,
                   paired && !shared_gate,next==0 ? int(n.left==rail[0])+int(p.left==rail[1]) : 0};
            for (int s:{0,1}) if (m.pair[s].edge>=0 && !bands[s].empty()) {
                const auto& last=bands[s].back();
                if (m.x!=last.x+2) ++m.breaks;
            }
            moves.push_back(m);
        }
        std::stable_sort(moves.begin(),moves.end(),[](const Move& a,const Move& b) {
            return std::make_tuple(a.x,a.split,a.breaks,-a.shared,-a.supply_start)<
                   std::make_tuple(b.x,b.split,b.breaks,-b.shared,-b.supply_start);
        });
        // Share the root quota among starting edges so an arbitrary first net
        // cannot consume the search before other Euler endpoints are visited.
        const size_t slice=depth==0 ? (quota-nodes)/std::max<size_t>(moves.size(),1) : quota;
        for (const auto& m:moves) {
            if (nodes>=quota || Clock::now()>=deadline || cancelled()) break;
            for (int s:{0,1}) if (m.pair[s].edge>=0) {
                --gates_left[edges[s][m.pair[s].edge].gate][s];
                used[s][m.pair[s].edge]=true;
                bands[s].push_back({m.pair[s],m.x});
            }
            dfs(m.x+2,breaks+m.breaks,shared+m.shared,splits+m.split,std::min(quota,nodes+slice),depth+1);
            for (int s:{0,1}) if (m.pair[s].edge>=0) {
                ++gates_left[edges[s][m.pair[s].edge].gate][s];
                used[s][m.pair[s].edge]=false;
                bands[s].pop_back();
            }
        }
    }

public:
    EulerSearch(const Cell& part,const PlacementFeedback* budget):feedback(budget) {
        std::map<std::string,int> nets;
        auto id=[&](const std::string& net) {
            auto [it,added]=nets.emplace(net,int(nets.size()));
            if (added) signal.push_back(!is_supply(net) && net!="VBB" && net!="VPP");
            return it->second;
        };
        rail={id("VSS"),id("VDD")};
        std::map<std::tuple<bool,int,int,int>,int> last;
        for (const auto& f:part.devices) {
            auto& side=edges[f.pmos];
            int g=id(f.gate),d=id(f.drain),s=id(f.source);
            gates_left.resize(nets.size());
            ++gates_left[g][f.pmos];
            auto key=std::make_tuple(f.pmos,g,std::min(d,s),std::max(d,s));
            side.push_back({&f,g,d,s,last.count(key) ? last.at(key) : -1});
            last[key]=int(side.size())-1;
            used[f.pmos].push_back(false);
        }
    }

    std::vector<Placement> run(const Cell& whole,Clock::time_point check_end,size_t block) {
        int minimum=2*int(std::max(edges[0].size(),edges[1].size()));
        size_t limit=0;
        struct Selected {Face face; Score score; Placement layout; bool full;};
        std::vector<Selected> selected;
        size_t partial=0, shape=0;
        std::set<std::string> diagnosed;
        // Each pass ranks only newly reachable widths. Tight rejected faces
        // must not set the pool's width bound for the next pass.
        for (int slack:{0,2,4,8,16,int(6*(edges[0].size()+edges[1].size()))}) {
            const auto now=Clock::now();
            if (now>=check_end || cancelled()) break;
            width_limit=minimum+slack;
            if (width_limit<=previous_width) continue;
            pool.clear();
            per_face.clear();
            deadline=now+(check_end-now)/2;
            for (bool split:{false,true}) {
                split_gates=split;
                limit+=16000;
                dfs(0,0,0,0,limit,0);
            }
            try {
                for (const auto& [score,candidate]:pool) {
                    if (Clock::now()>=check_end || cancelled()) break;
                    const auto& [face,order]=candidate;
                    auto existing=std::find_if(selected.begin(),selected.end(),
                        [&](const Selected& entry){return entry.face==face;});
                    if (existing!=selected.end() && existing->full) continue;
                    Placement p{{},{},score[0]};
                    for (int s:{0,1}) for (const auto& site:order[s])
                        (s ? p.p : p.n).push_back({*edges[s][site.step.edge].fet,site.x,site.step.flipped});

                    ++shape;
                    std::string reason;
                    if (!n7::local_od_ok(p,reason)) {
                        if (diagnosed.insert(reason).second)
                            search_log("enclosed-od rejected source=euler block=",block," shape=",shape,
                                       " intended_columns=",p.width," printed_cpp=",n7::width(p)/n7::pitch," ",reason);
                        continue;
                    }
                    // A full witness also satisfies every mandatory group.
                    const auto all=n7::block_contacts(whole,p,true);
                    const bool full=n7::block_contacts_feasible(all,check_end);
                    if (!full) {
                        if (partial==2 || existing!=selected.end()) continue;
                        const auto mandatory=n7::block_contacts(whole,p,false);
                        if (mandatory.size()==all.size() ||
                            !n7::block_contacts_feasible(mandatory,check_end)) continue;
                        ++partial;
                    }
                    if (existing==selected.end()) selected.push_back({face,score,std::move(p),full});
                    else {
                        --partial;
                        *existing={face,score,std::move(p),true};
                    }
                    if (selected.size()==4) break;
                }
            } catch (const n7::ContactCheckInconclusive&) {
                break;
            }
            if (selected.size()==4) break;
            previous_width=width_limit;
        }
        std::stable_sort(selected.begin(),selected.end(),[](const Selected& a,const Selected& b) {
            return a.score<b.score;
        });
        std::vector<Placement> result;
        for (auto& entry:selected) result.push_back(std::move(entry.layout));
        return result;
    }
};
}

std::vector<Placement> euler_candidates(const Cell& part,const Cell& whole,
                                        Clock::time_point deadline,size_t block,const PlacementFeedback* feedback) {
    auto now=Clock::now();
    if (part.devices.empty() || deadline<=now) return {};
    EulerSearch search(part,feedback);
    return search.run(whole,deadline,block);
}
}
