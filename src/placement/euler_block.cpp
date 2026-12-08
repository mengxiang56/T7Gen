#include "placement/euler_block.hpp"
#include "placement/placement_internal.hpp"
#include "tech/tsmc7/block_contacts.hpp"
#include <algorithm>
#include <map>
#include <set>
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
using Score=std::array<int,4>; // width, island breaks, negative shared gates, signal span
using Face=std::array<int,5>; // width and both diffusion ends of both bands
constexpr size_t pool_limit=128;
constexpr size_t candidates_per_face=4;
struct Candidate {Face face; Bands bands;};

class EulerSearch {
    std::array<std::vector<Edge>,2> edges;
    std::array<std::vector<bool>,2> used;
    Bands bands;
    std::vector<bool> signal;
    std::vector<std::array<int,2>> gates_left;
    std::multimap<Score,Candidate> pool;
    std::map<Face,unsigned> per_face;
    size_t nodes=0;
    int width_limit=0;
    bool split_gates=false;
    Clock::time_point deadline;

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

    void remember(int width,int breaks,int shared) {
        Score score{width,breaks,-shared,0};
        if (pool.size()==pool_limit && score>pool.rbegin()->first) return;
        Face face{width,-1,-1,-1,-1};
        std::vector<std::pair<int,int>> spans(signal.size(),{width,0});
        for (int s:{0,1}) {
            const auto& band=bands[s];
            if (band.empty()) continue;
            if (!band.front().x) face[1+2*s]=band.front().step.left;
            if (band.back().x+2==width) face[2+2*s]=band.back().step.right;
            for (const auto& site:band) {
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
            if (signal[i]) score[3]+=std::max(0,spans[i].second-spans[i].first);

        // Width passes can visit the same finished layout more than once.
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

    void dfs(int next,int breaks,int shared,size_t quota,int depth) {
        if (nodes>=quota || Clock::now()>=deadline) return;
        ++nodes;
        int remaining=std::max(edges[0].size()-bands[0].size(),edges[1].size()-bands[1].size());
        if (!split_gates) {
            remaining=0;
            for (auto count:gates_left) remaining+=std::max(count[0],count[1]);
        }
        if (!remaining) {
            if (next<=width_limit) remember(next,breaks,shared);
            return;
        }
        if (next+2*remaining>width_limit || (pool.size()==pool_limit && next+2*remaining>pool.rbegin()->first[0])) return;

        struct Move {std::array<Step,2> pair;int x,breaks,shared;};
        std::vector<Move> moves;
        auto nsteps=steps(0),psteps=steps(1);
        for (const auto& n:nsteps) for (const auto& p:psteps) {
            const bool paired=n.edge>=0 && p.edge>=0;
            if (n.edge<0 && p.edge<0) continue;
            const bool shared_gate=paired && edges[0][n.edge].gate==edges[1][p.edge].gate;
            if (paired && !shared_gate && (!split_gates ||
                !signal[edges[0][n.edge].gate] || !signal[edges[1][p.edge].gate])) continue;
            Move m{{n,p},std::max({next,earliest(0,n),earliest(1,p)}),0,shared_gate};
            for (int s:{0,1}) if (m.pair[s].edge>=0 && !bands[s].empty()) {
                const auto& last=bands[s].back();
                if (m.x!=last.x+2) ++m.breaks;
            }
            moves.push_back(m);
        }
        std::stable_sort(moves.begin(),moves.end(),[](const Move& a,const Move& b) {
            return std::make_tuple(a.x,a.breaks,-a.shared)<std::make_tuple(b.x,b.breaks,-b.shared);
        });
        // Share the root quota among starting edges so an arbitrary first net
        // cannot consume the search before other Euler endpoints are visited.
        const size_t slice=depth==0 ? (quota-nodes)/std::max<size_t>(moves.size(),1) : quota;
        for (const auto& m:moves) {
            if (nodes>=quota || Clock::now()>=deadline) break;
            for (int s:{0,1}) if (m.pair[s].edge>=0) {
                --gates_left[edges[s][m.pair[s].edge].gate][s];
                used[s][m.pair[s].edge]=true;
                bands[s].push_back({m.pair[s],m.x});
            }
            dfs(m.x+2,breaks+m.breaks,shared+m.shared,std::min(quota,nodes+slice),depth+1);
            for (int s:{0,1}) if (m.pair[s].edge>=0) {
                ++gates_left[edges[s][m.pair[s].edge].gate][s];
                used[s][m.pair[s].edge]=false;
                bands[s].pop_back();
            }
        }
    }

public:
    EulerSearch(const Cell& part,Clock::time_point end) : deadline(end) {
        std::map<std::string,int> nets;
        auto id=[&](const std::string& net) {
            auto [it,added]=nets.emplace(net,int(nets.size()));
            if (added) signal.push_back(!is_supply(net) && net!="VBB" && net!="VPP");
            return it->second;
        };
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

    std::vector<Placement> run(const Cell& whole,const Config& config,Clock::time_point check_end) {
        int minimum=2*int(std::max(edges[0].size(),edges[1].size()));
        size_t limit=0;
        // Widen in half-CPP columns, up to a fully disconnected ordering.
        for (int slack:{0,2,4,8,16,int(6*(edges[0].size()+edges[1].size()))}) {
            width_limit=minimum+slack;
            // H240 can also separate unlike signal gates with its mid-row
            // CPO. Reserve search effort for continuous shared-poly layouts.
            for (bool split:{false,true}) {
                split_gates=split;
                limit+=16000;
                dfs(0,0,0,limit,0);
            }
        }
        std::vector<Placement> result;
        std::set<Face> accepted;
        for (const auto& entry:pool) {
            if (Clock::now()>=check_end) break;
            const auto& [face,order]=entry.second;
            if (accepted.count(face)) continue;
            Placement p{{},{},entry.first[0]};
            for (int s:{0,1}) for (const auto& site:order[s])
                (s ? p.p : p.n).push_back({*edges[s][site.step.edge].fet,site.x,site.step.flipped});
            auto groups=n7::block_diffusions(whole,p,config);
            try {
                if (!n7::block_contacts_feasible(groups,check_end)) continue;
            } catch (const n7::ContactCheckInconclusive&) {
                break;
            }
            accepted.insert(face);
            result.push_back(std::move(p));
            if (result.size()==4) break;
        }
        return result;
    }
};
}

std::vector<Placement> euler_candidates(const Cell& part,const Cell& whole,const Config& config,
                                        Clock::time_point deadline) {
    auto now=Clock::now();
    if (part.devices.empty() || deadline<=now) return {};
    EulerSearch search(part,now+(deadline-now)/2);
    return search.run(whole,config,deadline);
}
}
