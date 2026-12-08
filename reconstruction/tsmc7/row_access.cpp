#include "multirow.hpp"
#include "physical_tracks.hpp"
#include <z3++.h>
#include <chrono>
#include <map>
#include <numeric>
#include <limits>

namespace stdgen::n7 {
namespace {
using Clock=std::chrono::steady_clock;
using Box=Rectangle;
using XY=std::pair<int,int>;
int cx(const Box& b) {return (b.left+b.right)/2;}
int cy(const Box& b) {return (b.bottom+b.top)/2;}
bool covers(const Box& b,int x,int y) {return x>=b.left && x<=b.right && y>=b.bottom && y<=b.top;}

// Only legalize a stack of horizontal M0/M2 and vertical M1 rectangles.
// Unsupported upper trees retain their original connected candidate.
struct Conductors {
    std::vector<Box> boxes;
    std::vector<int> parent,tracks[3];
    std::map<int,std::set<int>> lower,upper;
    std::map<int,std::string> pins;
    std::set<int> supplies;
    int root(int id) {
        while (id!=parent[id]) {parent[id]=parent[parent[id]];id=parent[id];}
        return id;
    }
    void add(int level,Box b) {
        int id=boxes.size();
        tracks[level].push_back(id);parent.push_back(id);boxes.push_back(b);
    }
    int hit(int level,int x,int y) const {
        int found=-1;
        for (int i:tracks[level]) if (covers(boxes[i],x,y)) {
            if (found!=-1) return -1;
            found=i;
        }
        return found;
    }
    bool read(const RowGeometry& g,int w,int rows) {
        for (auto b:g.boxes) if (b.layer>=33 && b.layer<=35) return false;
        std::set<int> axes{rows*height};
        for (int r=0;r<rows;++r) {
            axes.insert(r*height);
            for (int t:{2,4,6,8}) axes.insert(r*height+(r%2 ? height-y(t):y(t)));
        }
        for (int y0:axes) {
            int mask=0;
            std::vector<XY> cuts;
            for (auto b:g.boxes) if (b.layer==180 && b.bottom<y0 && y0<b.top &&
                (b.mask==255 || b.mask==256)) {
                if (b.left!=0 || b.right!=w || (mask && mask!=b.mask)) return false;
                mask=b.mask;
            }
            if (!mask) return false;
            for (auto b:g.boxes) if (b.layer==180 && b.mask==(mask==255?109:110) &&
                b.bottom<y0 && y0<b.top) cuts.emplace_back(b.left,b.right);
            std::sort(cuts.begin(),cuts.end());
            const int half=y0%height==0?60:20;
            int left=0;
            auto interval=[&](int right) {
                if (left<right) add(0,{180,mask,left,y0-half,right,y0+half});
            };
            for (auto [a,b]:cuts) {interval(std::min(a,w));left=std::max(left,b);}
            interval(w);
        }
        for (int level:{1,2}) {
            bool vertical=level==1;
            std::map<XY,std::vector<XY>> stripes;
            for (auto b:g.boxes) if (b.layer==30+level) {
                if ((b.mask!=255 && b.mask!=256) ||
                    (vertical ? b.right-b.left!=74 : b.top-b.bottom!=40)) return false;
                stripes[{b.mask,vertical?cx(b):cy(b)}].emplace_back(vertical?b.bottom:b.left,vertical?b.top:b.right);
            }
            for (auto& [key,ranges]:stripes) {
                auto [mask,axis]=key;
                std::sort(ranges.begin(),ranges.end());
                int lo=ranges[0].first,hi=ranges[0].second;
                auto finish=[&]() {
                    add(level,vertical?Box{31,mask,axis-37,lo,axis+37,hi}:Box{32,mask,lo,axis-20,hi,axis+20});
                };
                for (auto [a,b]:ranges) {
                    if (a>hi) {finish();lo=a;}
                    hi=std::max(hi,b);
                }
                finish();
            }
        }

        for (auto b:g.boxes) if ((b.layer==159 || b.layer==51) && b.mask==250) {
            int level=b.layer==159?0:1;
            int a=hit(level,cx(b),cy(b)),k=hit(level+1,cx(b),cy(b));
            if (a<0 || k<0) return false;
            parent[root(a)]=root(k);
            (level==0?lower:upper)[k].insert(a);
        }
        for (const auto& l:g.labels) if (l.layer==202 && (l.type==31 || l.type==32)) {
            int id=hit(l.type-30,l.x,l.y);
            if (id<0) return false;
            auto [it,ok]=pins.emplace(root(id),l.name);
            if (!ok && it->second!=l.name) return false;
        }
        for (int i:tracks[0]) if (cy(boxes[i])%height==0) supplies.insert(root(i));
        return true;
    }
};

struct Stem {
    std::set<int> sites;
    z3::expr x,bottom,top;
};
struct Bar {
    std::set<int> stems;
    z3::expr track,left,right;
};
bool square_neighbors(const XY& a,const XY& b) {
    int dx=std::max(0,std::abs(a.first-b.first)-40),dy=std::max(0,std::abs(a.second-b.second)-40);
    return (std::min(dx,dy)<100 && std::max(dx,dy)<178) ||
           (std::min(dx,dy)>=100 && int64_t(dx)*dx+int64_t(dy)*dy<174*174);
}
// The square VIA0 decomposition rule first peels cuts with at most two
// neighbors. Eliminate dense four-cut cliques, then the remaining 3-core.
std::vector<std::set<int>> dense_clusters(const std::map<XY,int>& contacts) {
    std::vector<XY> pts;
    std::vector<int> owners;
    for (auto [p,n]:contacts) {pts.push_back(p);owners.push_back(n);}
    std::vector<std::set<int>> adj(pts.size());
    for (size_t i=0;i<pts.size();++i) for (size_t j=0;j<i;++j)
        if (square_neighbors(pts[i],pts[j])) {adj[i].insert(j);adj[j].insert(i);}
    std::set<std::set<int>> out;
    for (size_t i=0;i<pts.size();++i) for (int j:adj[i]) if (j<int(i))
        for (int k:adj[j]) if (k<j && adj[i].count(k))
            for (int q:adj[k]) if (q<k && adj[i].count(q) && adj[j].count(q))
                out.insert({owners[i],owners[j],owners[k],owners[q]});
    if (!out.empty()) return {out.begin(),out.end()};
    bool changed=true;
    while (changed) {
        changed=false;
        for (size_t i=0;i<adj.size();++i) if (!adj[i].empty() && adj[i].size()<=2) {
            for (int j:adj[i]) adj[j].erase(i);
            adj[i].clear();changed=true;
        }
    }
    std::set<int> rest;
    for (size_t i=0;i<adj.size();++i) if (!adj[i].empty()) rest.insert(owners[i]);
    if (!rest.empty()) out.insert(rest);
    return {out.begin(),out.end()};
}
}

// Compute windows on the printed pin stripe, including the cut and the
// upper-metal landing pad. Multiple options are alternate routes for one pin.
std::vector<int> access_sites(const RowGeometry& g,Box b,int w,int h) {
    const bool vertical=b.layer==31;
    const int axis=vertical?cx(b):cy(b);
    std::vector<int> sites;
    for (int k=vertical ? 40 : 88;k<(vertical?h:w);k+=vertical ? 80 : 88) {
        if (k-80<(vertical?b.bottom:b.left) || k+80>(vertical?b.top:b.right)) continue;
        int px=vertical?axis:k,py=vertical?k:axis;
        Box cut{vertical?51:52,vertical?b.mask:290,px-20,py-20,px+20,py+20};
        Box pad=vertical?Box{32,(py/80)%2?255:256,px-80,py-20,px+80,py+20}:
                         Box{33,(px/88)%2?316:315,px-24,py-80,px+24,py+80};
        if (pad.left<0 || pad.right>w || pad.bottom<0 || pad.top>h) continue;
        if (std::any_of(g.boxes.begin(),g.boxes.end(),[&](const Box& other){
                return (other.mask!=250 && track_conflict(cut,other)) ||
                       (other.layer==cut.layer && other.mask==250 &&
                        covers(other,px,py)) || track_conflict(pad,other);
            })) continue;
        sites.push_back(k);
    }
    return sites;
}

bool native_metal_edges_ok(const RowGeometry& g,int w,int rows) {
    const int h=height*rows;
    std::vector<Box> stripes;
    for (const auto& b:g.boxes) {
        if (b.layer==32 && !m2_inside_sides(b,w)) return false;
        if (b.layer==31) stripes.push_back(b);
    }
    // The raw router can contribute several overlapping 140 nm pads.
    std::sort(stripes.begin(),stripes.end(),[](Box a,Box b){
        return std::tie(a.left,a.right,a.mask,a.bottom)<std::tie(b.left,b.right,b.mask,b.bottom);
    });
    std::vector<Box> merged;
    for (auto b:stripes) {
        if (b.bottom<40 || b.top>h-40) return false;
        if (!merged.empty() && merged.back().left==b.left && merged.back().mask==b.mask &&
            merged.back().right==b.right && merged.back().top>=b.bottom)
            merged.back().top=std::max(b.top,merged.back().top);
        else merged.push_back(b);
    }
    for (auto a:merged) {
        if (a.top-a.bottom<280 || !legal_m1_length(a.top-a.bottom)) return false;
        for (auto b:merged) {
            if (a.left==b.left && a.top<b.bottom && b.bottom-a.top<240) return false;
            if ((a.left==b.left || a.left==w-b.right) && h-a.top+b.bottom<240) return false;
        }
    }
    for (auto cut:g.boxes) if ((cut.layer==159 || cut.layer==51) && cut.mask==250) {
        if (std::none_of(merged.begin(),merged.end(),[&](Box b){
            return b.left<=cut.left && cut.right<=b.right && b.bottom+60<=cut.bottom && cut.top+60<=b.top;
        })) return false;
        if (cut.layer==159) {
            int delta=std::abs(cx(cut)-pitch*((cx(cut)+pitch/2)/pitch));
            if (delta!=0 && delta!=5) return false;
            for (auto c:g.boxes) if (c.layer==180 && (c.mask==109 || c.mask==110) &&
                c.bottom<cy(cut) && cy(cut)<c.top) {
                int t=local_track((cy(cut)-40)/40);
                if (c.mask==m0_mask(t)-146 && std::abs(cx(cut)-cx(c))<62) return false;
            }
        }
    }
    return true;
}
RowGeometry shape_pin_stems(const RowGeometry& original,int w,int rows) {
    RowGeometry g=original;
    std::map<XY,std::vector<XY>> axes;
    for (const auto& b:g.boxes) if (b.layer==31)
        axes[{b.mask,cx(b)}].emplace_back(b.bottom,b.top);
    g.boxes.erase(std::remove_if(g.boxes.begin(),g.boxes.end(),[](Box b){return b.layer==31;}),g.boxes.end());
    std::vector<Box> stems;
    for (auto& [axis,ranges]:axes) {
        std::sort(ranges.begin(),ranges.end());
        for (auto [a,b]:ranges) {
            if (!stems.empty() && cx(stems.back())==axis.second && stems.back().mask==axis.first && stems.back().top>=a)
                stems.back().top=std::max(stems.back().top,b);
            else stems.push_back({31,axis.first,axis.second-37,a,axis.second+37,b});
        }
    }
    int h=rows*height;
    for (auto& stem:stems) {
        bool pin=false;
        int required_lo=h,required_hi=0;
        for (const auto& l:g.labels) if (l.layer==202 && l.type==31 && covers(stem,l.x,l.y)) {
            pin=true;required_lo=std::min(required_lo,l.y);required_hi=std::max(required_hi,l.y);
        }
        for (const auto& via:g.boxes) if ((via.layer==159 || via.layer==51) && via.mask==250 && covers(stem,cx(via),cy(via))) {
            required_lo=std::min(required_lo,cy(via)-80);required_hi=std::max(required_hi,cy(via)+80);
        }
        if (required_lo>required_hi || required_lo<0 || required_hi>h) continue; // exterior PG
        if (!pin && stem.bottom>=60 && stem.top<=h-60) continue;
        int best=std::numeric_limits<int>::max();
        Box replacement=stem;
        for (int lo=40;lo<=required_lo;lo+=20) for (int hi=std::max(lo+280,((required_hi+19)/20)*20);hi<=h-40;hi+=20) {
            if (!legal_m1_length(hi-lo)) continue;
            Box option{31,stem.mask,stem.left,lo,stem.right,hi};
            bool seam=false;
            for (const auto& other:stems) if (other.left==stem.left || other.left==w-stem.right) {
                auto b=&other==&stem ? option:other;
                if (h-hi+b.bottom<240 || h-b.top+lo<240) seam=true;
            }
            if (seam) continue;
            int cost=std::abs(stem.bottom-lo)+std::abs(stem.top-hi)+(lo<60 || hi>h-60 ? h : 0);
            if (cost>=best || (pin && access_sites(g,option,w,h).size()<2)) continue;
            if (std::any_of(stems.begin(),stems.end(),[&](const Box& s){return &s!=&stem && track_conflict(option,s);})) continue;
            best=cost;replacement=option;
        }
        stem=replacement;
    }
    g.boxes.insert(g.boxes.end(),stems.begin(),stems.end());
    return g;
}

bool pin_windows(const RowGeometry& g,const Cell& cell,int w,int rows,std::string& failure) {
    int h=rows*height;
    std::string evidence;
    for (const auto& name:cell.pins) {
        if (name=="VPP" || name=="VBB" || name=="VDD" || name=="VSS") continue;
        std::set<std::tuple<int,int,int>> sites;
        std::string axes;
        for (const auto& l:g.labels) if (l.name==name && l.layer==202 && (l.type==31 || l.type==32))
            for (const auto& b:g.boxes) if (b.layer==l.type && covers(b,l.x,l.y)) {
                axes+=" M"+std::to_string(b.layer-30)+"@"+std::to_string((b.layer==31?cx(b):cy(b))/2.0);
                axes+="["+std::to_string(b.bottom/2.0)+","+std::to_string(b.top/2.0)+"]";
                if (b.layer==31 && (b.bottom<40 || b.top>h-40)) continue;
                for (int k:access_sites(g,b,w,h)) sites.emplace(b.layer,b.layer==31?cx(b):k,b.layer==31?k:cy(b));
            }
        if (sites.size()<2) {
            failure="pin="+name+" available="+std::to_string(sites.size())+" required=2 axes_nm="+axes;
            return false;
        }
        evidence+=" pin="+name+" access_xy_nm=";
        for (auto [level,px,py]:sites) evidence+="("+std::to_string(px/2)+","+std::to_string(py/2)+")";
    }
    // Include the unlabeled M1 obstacles that caused trim markers near the
    // external PG endpoints. Only an actual square rail cut exempts a stem.
    for (const auto& b:g.boxes) if (b.layer==31 && (b.bottom<40 || b.top>h-40)) {
        bool lower=b.bottom<40,upper=b.top>h-40;
        for (const auto& via:g.boxes) if (via.layer==159 && via.mask==250 && covers(b,cx(via),cy(via))) {
            if (cy(via)<=20) lower=false;
            if (cy(via)>=h-20) upper=false;
        }
        if (lower || upper) {
            failure="exposed M1 obstacle x_nm="+std::to_string(cx(b)/2.0)+" edge="+(lower?"bottom":"top");
            return false;
        }
    }
    failure=std::move(evidence);
    return true;
}

std::optional<RowGeometry> legalize_row_access(const RowGeometry& original,int w,int rows,
                                               Clock::time_point deadline,unsigned seed) {
    if (Clock::now()>=deadline) return {};
    Conductors wires;
    const int h=rows*height;
    if (!wires.read(original,w,rows) || wires.pins.empty()) return {};
    auto& b=wires.boxes;
    std::map<int,std::set<int>> trunks;
    std::set<int> exported;
    for (auto& [j,stems]:wires.upper) if (stems.size()>1) {
        trunks[j]=stems;exported.insert(wires.root(j));
    }
    // A real M2 port removes the need for the outside router to drop a
    // VIA1 beside an internal jumper. Prefer stems away from reflected ends.
    for (const auto& [net,name]:wires.pins) if (!exported.count(net)) {
        int best=-1;
        std::pair<int,int> score{-1,-1};
        for (int i:wires.tracks[1]) if (wires.root(i)==net) {
            auto rank=std::make_pair(std::min(cx(b[i]),w-cx(b[i])),b[i].top-b[i].bottom);
            if (rank>score) {best=i;score=rank;}
        }
        if (best<0) return {};
        trunks[-best-1]={best};
    }
    z3::context ctx;
    z3::solver sat(ctx);
    sat.set("random_seed",seed);
    auto integer=[&](const char* prefix,int id){return ctx.int_const((prefix+std::to_string(id)).c_str());};
    std::map<int,Stem> stems;
    for (int i:wires.tracks[1]) {
        auto& landings=wires.lower[i];
        if (landings.empty() && std::none_of(trunks.begin(),trunks.end(),[&](auto& bar){return bar.second.count(i);})) continue;
        auto x=integer("x",i),lo=integer("b",i),hi=integer("t",i);
        std::set<int> sites;
        z3::expr_vector allowed(ctx);
        for (int at=pitch;at<w;at+=pitch) {
            if (std::abs(at-cx(b[i]))>4*pitch && !wires.supplies.count(wires.root(i))) continue;
            if (std::all_of(landings.begin(),landings.end(),[&](int a){return b[a].right-b[a].left>=76 && b[a].left+33<=at && at<=b[a].right-33;})) {
                sites.insert(at);
                allowed.push_back(x==at);
            }
        }
        if (allowed.empty() || Clock::now()>=deadline) return {};
        sat.add(z3::mk_or(allowed));
        if (wires.supplies.count(wires.root(i))) {sat.add(x==cx(b[i]));sat.add(lo==b[i].bottom);sat.add(hi==b[i].top);}
        else {
            // The 30 nm setback leaves a common cut window at each
            // H240 boundary. Either band alone, or one conductor across
            // both bands, uses the same physical trim grid.
            z3::expr_vector bottoms(ctx),tops(ctx);
            for (int row=0;row<rows;++row) {
                bottoms.push_back(lo==row*height+60);
                if (!row) bottoms.push_back(lo==40);
                tops.push_back(hi==(row+1)*height-60);
                if (row+1==rows) tops.push_back(hi==h-40);
            }
            sat.add(z3::mk_or(bottoms));
            sat.add(z3::mk_or(tops));
            sat.add(hi-lo==280 || hi-lo>=360);
            // Square VIA0 has 10 nm half-size and requires another
            // 30 nm on both M1 ends (H240.M1.EN.1).
            for (int a:landings) {sat.add(lo<=cy(b[a])-80);sat.add(hi>=cy(b[a])+80);}
        }
        for (const auto& [id,other]:stems) {
            sat.add(x!=other.x || hi+240<=other.bottom || other.top+240<=lo);
            if (!wires.supplies.count(wires.root(i)) && !wires.supplies.count(wires.root(id)))
                sat.add((x!=other.x && x+other.x!=w) || (hi+240<=h+other.bottom && other.top+240<=h+lo));
        }
        sat.add(hi-lo<=h-240);
        stems.emplace(i,Stem{std::move(sites),x,lo,hi});
    }
    std::map<int,Bar> bars;
    for (auto& [j,ids]:trunks) {
        auto k=integer("y",j),left=integer("l",j),right=integer("r",j);
        sat.add(k>=1 && k<h/80-1);
        sat.add(left>=m2_side_clearance && right<=w-m2_side_clearance && right-left>=368);
        auto y=40+80*k;
        if (Clock::now()>=deadline) return {};
        for (int id:ids) {
            auto& a=stems.at(id);
            sat.add(a.bottom<=y-80 && a.top>=y+80);
            sat.add(left<=a.x-80 && right>=a.x+80);
        }
        for (const auto& [id,other]:bars) {
            sat.add(k!=other.track || right+232<=other.left || other.right+232<=left);
            for (int a:ids) for (int o:other.stems) {
                const auto& a_sites=stems.at(a).sites;
                const auto& o_sites=stems.at(o).sites;
                if (std::none_of(a_sites.begin(),a_sites.end(),[&](int site){return o_sites.count(site);})) continue;
                auto apart=stems.at(a).x!=stems.at(o).x;
                sat.add(apart || k-other.track>=3 || other.track-k>=3);
                sat.add(apart || (k-other.track<=h/80-3 && other.track-k<=h/80-3));
            }
        }
        bars.emplace(j,Bar{ids,k,left,right});
    }
    // VIA0 may move 2.5 nm off the column center next to an M0 cut.
    auto contact_x=[&](int segment,int x){return x<b[segment].left+38 ? x+5 : x>b[segment].right-38 ? x-5 : x;};
    std::map<std::pair<int,int>,int> landing_y;
    for (const auto& cut:original.boxes) if (cut.layer==159 && cut.mask==250) {
        int lo=wires.hit(0,cx(cut),cy(cut)),hi=wires.hit(1,cx(cut),cy(cut));
        if (lo<0 || hi<0) return {};
        landing_y[{hi,lo}]=cy(cut);
    }
    for (;;) {
        auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-Clock::now()).count();
        if (ms<1) return {};
        if (deadline!=Clock::time_point::max()) sat.set("timeout",static_cast<unsigned>(ms));
        if (sat.check()!=z3::sat) return {};
        auto model=sat.get_model();
        auto value=[&](const z3::expr& e){return model.eval(e,true).get_numeral_int();};
        std::map<XY,int> vias;
        for (auto& [i,a]:stems) for (int seg:wires.lower[i])
            vias[{contact_x(seg,value(a.x)),landing_y.at({i,seg})}]=i;
        auto clusters=dense_clusters(vias);
        if (!clusters.empty()) {
            for (auto& cluster:clusters) {
                z3::expr_vector different(ctx);
                for (int i:cluster) different.push_back(stems.at(i).x!=value(stems.at(i).x));
                sat.add(z3::mk_or(different));
            }
            continue;
        }
        RowGeometry g;
        for (auto a:original.boxes)
            if (a.layer!=31 && a.layer!=32 && a.layer!=51 && a.layer!=159) g.boxes.push_back(a);
        for (auto a:original.labels)
            if (a.layer!=202 || (a.type!=31 && a.type!=32)) g.labels.push_back(a);
        auto mask=[](int x){return x/pitch%2?256:255;};
        for (auto [point,id]:vias) {
            auto [x,y]=point;g.box(159,250,x-20,y-20,x+20,y+20);
        }
        for (const auto& [i,a]:stems) {
            int x=value(a.x),lo=value(a.bottom),hi=value(a.top);
            for (const auto& [j,bar]:bars) if (bar.stems.count(i)) {
                int y=40+80*value(bar.track);
                lo=std::min(lo,y-80);hi=std::max(hi,y+80);
            }
            g.box(31,mask(x),x-37,lo,x+37,hi);
        }
        for (const auto& [j,bar]:bars) {
            int k=value(bar.track),y=40+80*k,low=w,high=0;
            for (int i:bar.stems) {
                int x=value(stems.at(i).x);
                low=std::min(low,x-80);high=std::max(high,x+80);
                for (int dt:{250,mask(x)}) g.box(51,dt,x-20,y-20,x+20,y+20);
            }
            int length=std::max(368,high-low);
            int left=std::clamp((low+high-length)/2,value(bar.left),value(bar.right)-length);
            g.box(32,k%2?255:256,left,y-20,left+length,y+20);
            auto pin=wires.pins.find(wires.root(*bar.stems.begin()));
            if (pin!=wires.pins.end()) g.text(202,pin->second,left+length/2,y,32);
        }
        // Check resulting phases and spacing on the same physical rule
        // implementation used by A*. Moving a stem must preserve its halo.
        Conductors updated;
        if (!updated.read(g,w,rows)) return {};
        for (int level:{1,2}) for (int a:updated.tracks[level]) for (int b:updated.tracks[level]) {
            if (a>=b || updated.root(a)==updated.root(b)) continue;
            if (track_conflict(updated.boxes[a],updated.boxes[b])) return {};
        }
        std::vector<Box> cuts;
        for (const auto& box:g.boxes) {
            if (box.layer!=159 && !(box.layer==51 && box.mask!=250)) continue;
            for (const auto& other:cuts) if (track_conflict(box,other)) return {};
            cuts.push_back(box);
        }
        return g;
    }
}
}
