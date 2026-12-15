#include "routing/single_row_contacts.hpp"
#include "tech/tsmc7/pin_access.hpp"
#include "tech/tsmc7/cuts.hpp"
#include <numeric>
#include <random>

namespace stdgen::routing_detail {
namespace {
struct Segment {
    int track,left,right;
    std::vector<int> sites;
};
struct Tree {
    std::vector<int> columns;
    std::vector<std::pair<int,int>> vias;
    int lane=-1;
    n7::Rectangle bar{};
    std::vector<n7::Rectangle> jumps;
};
// draw_tree always emits the V0-to-M1 edge at each selected site. The
// resulting narrow stem supplies the coverage assumed by the native cut
// solver. Reject a pair only when no allowed biases can fit. plan_cuts
// subsequently chooses one consistent assignment for the entire layout.
bool via_pair_fits(int c,int t,int d,int u,n7::NetRelation relation) {
    for (int a:n7::via0_shifts) for (int b:n7::via0_shifts)
        if (n7::native_via_pair_ok(c,t,a,d,u,b,relation)) return true;
    return false;
}
Point point(int c,int t,int z) {return {28*c,18*t,z,c};}
NetRoute draw_tree(const Job& job,const std::vector<Segment>& segments,const Tree& tree) {
    NetRoute n{job.name,{},{},{0,0,-1},true};
    auto edge=[&](int c,int t,int z,int d,int u,int k){
        n.edges.emplace_back(point(c,t,z),point(d,u,k));
    };
    for (const auto& group:job.contacts) {
        auto a=group.front();n.terminals.push_back(point(a.col,a.track,0));
        edge(a.col,a.track,0,a.col,a.track,1);
    }
    std::map<int,std::set<int>> stems;
    for (size_t i=0;i<segments.size();++i) {
        auto& s=segments[i];int c=tree.columns[i],t=s.track;
        int left=s.left,right=s.right;
        if (c>=0) {
            left=std::min(left,c);right=std::max(right,c);
            stems[c].insert(t);edge(c,t,1,c,t,2);edge(c,t,2,c,t,3);
        }
        for (int k=left;k<right;++k) edge(k,t,1,k+1,t,1);
    }
    if (tree.lane>=0) {
        int t=tree.lane;
        for (auto& [c,tracks]:stems) {
            tracks.insert(t);edge(c,t,3,c,t,4);edge(c,t,4,c,t,5);
        }
        for (int k=stems.begin()->first;k<stems.rbegin()->first;++k) edge(k,t,5,k+1,t,5);
    }
    for (const auto& [c,tracks]:stems)
        for (int t=*tracks.begin();t<*tracks.rbegin();t+=2) edge(c,t,3,c,t+2,3);
    if (job.external) n.pin=point(stems.begin()->first,*stems.begin()->second.begin(),3);
    return n;
}
}

// On each M0 track consecutive equal owners form one conducting segment.
// Give a net one M1 stem when its segments overlap, or join two stems on
// M2. Explore the most constrained net first, reserving the printed halos.
bool single_row_trunks(const Placement& p,const std::vector<Job>& fixed,
                       const std::function<bool(Placement,std::vector<NetRoute>)>& accept) {
    const int last=n7::last_column(p),w=n7::width(p);
    std::array<std::map<int,int>,4> pads;
    for (size_t j=0;j<fixed.size();++j) for (auto& group:fixed[j].contacts) {
        auto pt=group.front();
        auto [it,fresh]=pads[pt.track/2-1].emplace(pt.col,j);
        if (!fresh && it->second!=int(j)) return false;
    }
    std::vector<std::vector<Segment>> segments(fixed.size());
    for (int k=0;k<4;++k) {
        const auto& track=pads[k];
        for (auto it=track.begin();it!=track.end();) {
            int id=it->second,left=it->first;
            int lo=it==track.begin() ? 0 : std::prev(it)->first+2;
            auto next=std::next(it);
            while (next!=track.end() && next->second==id) ++next;
            int hi=next==track.end() ? last:next->first-2;
            auto& seg=segments[id].emplace_back(Segment{2*k+2,left,std::prev(next)->first,{}});
            for (int c=lo+(lo%2);c<=hi;c+=2) seg.sites.push_back(c);
            it=next;
        }
    }
    if (last>80 || fixed.size()>24) return false;
    std::vector<std::vector<Tree>> options(fixed.size());
    for (size_t j=0;j<fixed.size();++j) {
        auto& segs=segments[j];auto& bucket=options[j];
        if (segs.empty()) return false;
        if (segs.size()==1 && !fixed[j].external) {bucket.push_back({{-1},{},-1,{},{}});continue;}
        for (int span=0;span<=last;span+=2) for (int a=0;a+span<=last;a+=2) {
            int b=a+span;
            if (bucket.size()>=4096) break;
            if (segs.size()>10) return false;
            std::vector<int> columns;
            auto choose=[&](auto&& self,size_t i)->void {
                if (bucket.size()>=4096) return;
                if (i<segs.size()) {
                    for (int c:{a,b}) {
                        if (std::binary_search(segs[i].sites.begin(),segs[i].sites.end(),c)) {
                            columns.push_back(c);self(self,i+1);columns.pop_back();
                        }
                        if (a==b) break;
                    }
                    return;
                }
                if (std::find(columns.begin(),columns.end(),a)==columns.end() ||
                    std::find(columns.begin(),columns.end(),b)==columns.end()) return;
                Tree tree;tree.columns=columns;
                for (size_t k=0;k<columns.size();++k) {
                    int c=columns[k],t=segs[k].track;
                    for (auto [d,u]:tree.vias)
                        if (!via_pair_fits(c,t,d,u,n7::NetRelation::Same)) return;
                    tree.vias.emplace_back(c,t);
                }
                if (a==b) {bucket.push_back(std::move(tree));return;}
                for (int t:{2,4,6,8}) {
                    tree.lane=t;
                    int cy=n7::y(t)+40,mask=(t/2)%2 ? 255:256;
                    auto bar=n7::jumper(t,n7::x(a),n7::x(b),{t},w,368);
                    tree.bar={32,mask,bar.left,cy-20,bar.right,cy+20};
                    tree.jumps={{51,n7::m1_mask(a),n7::x(a)-20,cy-20,n7::x(a)+20,cy+20},
                                {51,n7::m1_mask(b),n7::x(b)-20,cy-20,n7::x(b)+20,cy+20}};
                    if (!n7::track_conflict(tree.jumps[0],tree.jumps[1],n7::NetRelation::Same))
                        bucket.push_back(tree);
                }
            };
            choose(choose,0);
        }
        if (bucket.empty()) return false;
        std::mt19937 rng(1);
        std::shuffle(bucket.begin(),bucket.end(),rng);
        std::stable_sort(bucket.begin(),bucket.end(),[](const Tree& x,const Tree& y){
            return (x.lane>=0)<(y.lane>=0);
        });
    }
    std::vector<size_t> order(fixed.size());
    std::iota(order.begin(),order.end(),0);
    std::stable_sort(order.begin(),order.end(),[&](size_t a,size_t b){return options[a].size()<options[b].size();});
    std::vector<const Tree*> chosen(fixed.size());
    unsigned examined=0;
    auto walk=[&](auto&& self,size_t i)->bool {
        if (i==order.size()) {
            std::vector<NetRoute> nets;
            auto placed=p;placed.narrow_m2_tracks=true;
            for (size_t j=0;j<fixed.size();++j) {
                placed.m2_jumps|=chosen[j]->lane>=0;
                nets.push_back(draw_tree(fixed[j],segments[j],*chosen[j]));
            }
            return accept(std::move(placed),std::move(nets));
        }
        auto j=order[i];
        for (const auto& tree:options[j]) {
            if (++examined>12000) return false;
            bool legal=true;
            for (size_t k=0;k<i && legal;++k) {
                size_t other=order[k];const auto& prior=*chosen[other];
                for (size_t a=0;a<tree.columns.size();++a) for (size_t b=0;b<prior.columns.size();++b) {
                    int c=tree.columns[a],d=prior.columns[b];
                    if (c>=0 && c==d) legal=false;
                    const auto& s=segments[j][a];const auto& t=segments[other][b];
                    if (s.track!=t.track) continue;
                    auto lo=[](const Segment& seg,int col){return col<0 ? seg.left:std::min(seg.left,col);};
                    if (std::max(lo(s,c)-std::max(t.right,d),lo(t,d)-std::max(s.right,c))<2) legal=false;
                }
                for (auto [a,t]:tree.vias) for (auto [b,u]:prior.vias)
                    if (!via_pair_fits(a,t,b,u,n7::NetRelation::Different)) legal=false;
                if (tree.lane>=0 && prior.lane>=0) {
                    if (n7::track_conflict(tree.bar,prior.bar)) legal=false;
                    for (auto a:tree.jumps) for (auto b:prior.jumps)
                        if (n7::track_conflict(a,b,n7::NetRelation::Different)) legal=false;
                }
            }
            if (legal) {chosen[j]=&tree;if (self(self,i+1)) return true;}
        }
        return false;
    };
    return walk(walk,0);
}
}
