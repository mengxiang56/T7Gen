#include "tech/tsmc7/paired_rows.hpp"
#include "tech/tsmc7/layout.hpp"
#include <functional>


namespace stdgen::n7 {
namespace {
using Pair=std::array<Placed,2>;
using Trail=std::vector<Pair>;
std::string end(const Placed& d,bool right) {
    return d.flipped==right ? d.fet.drain : d.fet.source;
}
bool join(const Pair& a,const Pair& b) {
    for (int i:{0,1}) if (end(a[i],true)!=end(b[i],false)) return false;
    return true;
}

// Traverse both diffusion graphs together; every step consumes an actual
// N/P transistor pair and preserves both left-to-right electrical connections.
std::vector<Trail> trails(const Placement& block) {
    if (block.p.size()!=block.n.size() || block.n.empty() || block.n.size()>8) return {};
    std::vector<Pair> pairs;
    for (const auto& n:block.n) {
        auto p=std::find_if(block.p.begin(),block.p.end(),[&](const Placed& d){return d.x==n.x;});
        if (p==block.p.end() || p->fet.gate!=n.fet.gate) return {};
        pairs.push_back({n,*p});
    }
    std::vector<Trail> out;
    Trail path;
    std::function<void(unsigned)> visit=[&](unsigned mask) {
        if (out.size()>=128) return;
        if (path.size()==pairs.size()) {out.push_back(path);return;}
        for (unsigned i=0;i<pairs.size();++i) if (!(mask&(1u<<i))) {
            for (bool nf:{false,true}) for (bool pf:{false,true}) {
                auto pair=pairs[i];pair[0].flipped=nf;pair[1].flipped=pf;
                if (!path.empty() && !join(path.back(),pair)) continue;
                path.push_back(pair);visit(mask|(1u<<i));path.pop_back();
            }
        }
    };
    visit(0);return out;
}
using Gates=std::set<std::string>;
Gates gates(const Placement& p) {
    Gates out;for (auto d:p.n) out.insert(d.fet.gate);return out;
}
int shared_inputs(const Placement& a,const Placement& b) {
    auto x=gates(a),y=gates(b);int n=0;
    for (auto& name:x) n+=y.count(name);
    return n;
}
bool drives(const Placement& driver,const Placement& inverter) {
    auto& gate=inverter.n.front().fet.gate;
    for (auto band:{&driver.n,&driver.p}) for (const auto& d:*band)
        if (d.fet.source==gate || d.fet.drain==gate) return true;
    return false;
}
using Rows=std::array<std::vector<std::optional<Pair>>,2>;
using Score=std::tuple<int,int,int,int>;
Score score(const Rows& rows) {
    int common=0,pode=0;
    std::map<std::string,std::pair<int,int>> spans;
    for (size_t x=0;x<rows[0].size();++x) {
        auto& a=rows[0][x];auto& b=rows[1][x];
        common+=a && b && a->front().fet.gate==b->front().fet.gate;
        for (int r:{0,1}) {
            const auto& line=rows[r];
            if (!line[x]) {
                if (rows[1-r][x] && ((x && line[x-1]) || (x+1<line.size() && line[x+1]))) ++pode;
                continue;
            }
            for (auto& d:*line[x]) {
                int k=2*x;
                for (const auto& name:{end(d,false),d.fet.gate,end(d,true)}) {
                    if (!rail(name)) {
                        auto& span=spans.try_emplace(name,k,k).first->second;
                        span.first=std::min(span.first,k);span.second=std::max(span.second,k);
                    }
                    ++k;
                }
            }
        }
    }
    std::vector<int> crossing(rows[0].size()*2+1);
    int wl=0;
    for (const auto& [_,s]:spans) {
        wl+=s.second-s.first;
        for (int i=s.first;i<s.second;++i) ++crossing[i];
    }
    return {-common,*std::max_element(crossing.begin(),crossing.end()),wl,-pode};
}
using Candidates=std::multimap<Score,Rows>;
void keep(Candidates& candidates,Rows rows,unsigned limit) {
    auto rank=score(rows);
    if (candidates.size()>=limit && candidates.rbegin()->first<=rank) return;
    candidates.emplace(rank,std::move(rows));
    if (candidates.size()>limit) candidates.erase(std::prev(candidates.end()));
}
std::vector<std::vector<std::optional<Pair>>> chains(const std::vector<Trail>& cones,const std::vector<Trail>& loads) {
    std::vector<std::vector<std::optional<Pair>>> out;
    for (auto& cone:cones) for (auto& load:loads) {
        std::vector<std::optional<Pair>> line(cone.begin(),cone.end());
        if (!join(cone.back(),load.front())) line.resize(line.size()+2);
        line.push_back(load.front());out.push_back(std::move(line));
    }
    return out;
}
Candidates section(const std::array<size_t,2>& pair,const std::map<size_t,size_t>& loads,
                   const std::vector<std::vector<Trail>>& options) {
    Candidates best;
    for (int swap:{0,1}) {
        auto a=chains(options[pair[0]],options[loads.at(pair[swap])]);
        auto b=chains(options[pair[1]],options[loads.at(pair[1-swap])]);
        for (auto& u:a) for (auto& v:b) if (u.size()==v.size()) keep(best,{u,v},32);
    }
    return best;
}
void mirror(Rows& rows) {
    for (auto& row:rows) {
        std::reverse(row.begin(),row.end());
        for (auto& p:row) if (p) for (auto& d:*p) d.flipped=!d.flipped;
    }
}
Candidates concatenate(const Candidates& a,const Candidates& b,int sites,bool final) {
    Candidates candidates;
    for (const auto& [_,left]:a) for (auto [rank,right]:b) {
        int gap=final ? sites-int(left[0].size()+right[0].size()):2;
        if (int(left[0].size()+right[0].size())+gap>sites) continue;
        if (gap<0 || gap==1) continue;
        for (int row_swap:{0,1}) {
            if (row_swap) std::swap(right[0],right[1]);
            for (int flip:{0,1}) {
                if (flip) mirror(right);
                for (int flip_left:{0,1}) {
                    Rows both=left;if (flip_left) mirror(both);
                    if (!gap && (!join(*both[0].back(),*right[0].front()) ||
                                 !join(*both[1].back(),*right[1].front()))) continue;
                    for (int r:{0,1}) {
                        both[r].resize(both[r].size()+gap);
                        both[r].insert(both[r].end(),right[r].begin(),right[r].end());
                    }
                    keep(candidates,std::move(both),final ? 24:32);
                }
                if (flip) mirror(right);
            }
        }
    }
    return candidates;
}

// Pair cones with the most common control inputs. Each inverter must have one
// identifiable driver. The ordinary block solver handles other topologies.
std::vector<std::array<size_t,2>> pair_cones(const std::vector<Placement>& blocks,
                                            const std::vector<size_t>& logic) {
    std::vector<std::array<size_t,2>> best,path;
    int best_weight=0;
    std::function<void(unsigned,int)> visit=[&](unsigned remaining,int weight) {
        if (!remaining) {
            if (weight>best_weight) {best=path;best_weight=weight;}
            return;
        }
        size_t i=0;
        while (!(remaining&(1u<<i))) ++i;
        for (size_t j=i+1;j<logic.size();++j) if (remaining&(1u<<j)) {
            int common=shared_inputs(blocks[logic[i]],blocks[logic[j]]);
            if (!common) continue;
            path.push_back({logic[i],logic[j]});
            visit(remaining^(1u<<i)^(1u<<j),weight+common);
            path.pop_back();
        }
    };
    visit((1u<<logic.size())-1,0);
    return best;
}
}
std::vector<Placement> aligned_row_seeds(const std::vector<Placement>& blocks,int width_columns) {
    std::vector<size_t> logic,inv;
    for (size_t i=0;i<blocks.size();++i) {
        if (blocks[i].p.size()!=blocks[i].n.size() || blocks[i].n.empty()) return {};
        (blocks[i].n.size()==1 ? inv : logic).push_back(i);
    }
    // Bound the optional seed enumeration, independently of the block solver.
    if (logic.empty() || logic.size()>8 || logic.size()%2 || inv.size()!=logic.size()) return {};
    std::map<size_t,size_t> loads;
    for (auto id:inv) {
        std::vector<size_t> drivers;
        for (auto l:logic) if (drives(blocks[l],blocks[id])) drivers.push_back(l);
        if (drivers.size()!=1 || !loads.emplace(drivers[0],id).second) return {};
    }
    auto pairs=pair_cones(blocks,logic);
    if (pairs.empty()) return {};
    std::vector<std::vector<Trail>> options;
    for (const auto& b:blocks) {
        options.push_back(trails(b));if (options.back().empty()) return {};
    }
    auto candidates=section(pairs.front(),loads,options);
    for (size_t i=1;i<pairs.size();++i)
        candidates=concatenate(candidates,section(pairs[i],loads,options),width_columns/2,i+1==pairs.size());
    std::vector<Placement> out;
    for (auto& [_,rows]:candidates) {
        if (int(rows[0].size())>width_columns/2) continue;
        Placement p{};p.width=width_columns;p.extend_pode=true;
        for (int r:{0,1}) for (size_t i=0;i<rows[r].size();++i) if (rows[r][i])
            for (auto d:*rows[r][i]) {
                d.row=r;d.x=2*i;(d.fet.pmos?p.p:p.n).push_back(d);
            }
        out.push_back(std::move(p));
    }
    return out;
}
}
