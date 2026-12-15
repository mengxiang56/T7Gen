#include "tech/tsmc7/single_row_geometry.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "tech/tsmc7/physical_tracks.hpp"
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
    bool read(const RowGeometry& g,int w,int rows,bool broad_m2=false) {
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
                // Connectivity needs the centre line. Keep the original width
                // for drawing and halo checks on compact single-row M2 bars.
                if (broad_m2 && !vertical && b.top-b.bottom==80) {b.bottom+=20;b.top-=20;}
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
std::vector<int> cluster_owners(const std::map<XY,int>& contacts) {
    std::vector<Via0Interval> vias;
    std::vector<int> owners;
    for (auto [point,owner]:contacts) {
        vias.push_back({point.first,point.first,point.second});
        owners.push_back(owner);
    }
    std::vector<int> conflict;
    for (int i:via0_pattern_conflict(vias)) conflict.push_back(owners[i]);
    return conflict;
}

// Reconstruct each printed cut from its local track intersections. A short
// pitch on mask B is legal only for two physically long cuts, including
// the boundary grating cuts. Mirrored rows have the same local domains.
bool printed_cm0_ok(const RowGeometry& g,int width,int rows) {
    using Key=std::pair<int,int>; // row, CM0 mask
    std::map<Key,std::map<int,bool>> lengths;
    for (auto cut:g.boxes) {
        if (cut.layer!=180 || (cut.mask!=109 && cut.mask!=110)) continue;
        int row=cut.bottom/height;
        int center=cx(cut);
        if (row<0 || row>=rows || cut.bottom<0 || cut.top>(row+1)*height ||
            cut.right-cut.left!=48 || center<0 || center>width || center%(pitch/2)) return false;
        int first=height,last=0;
        for (int t:{2,4,6,8}) if (m0_mask(t)-146==cut.mask) {
            int axis=y(global_track(row,t));
            if (cut.bottom<axis && axis<cut.top) {
                first=std::min(first,axis-row*height-80);
                last=std::max(last,axis-row*height+80);
            }
        }
        if (cut.bottom!=row*height+first || cut.top!=row*height+last) return false;
        bool long_b=cut.mask==110 && last-first==320;
        auto& axis=lengths[{row,cut.mask}];
        if (!axis.emplace(center,long_b).second) return false;
        if (center>0 && center<width && !cm0_pair_ok(std::min(center,width-center),long_b)) return false;
    }
    for (const auto& [key,axis]:lengths)
        for (auto it=axis.begin();it!=axis.end();++it) {
            auto next=std::next(it);
            if (next!=axis.end() && !cm0_pair_ok(next->first-it->first,it->second && next->second)) return false;
        }
    return true;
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

bool native_metal_edges_ok(const RowGeometry& g,int w,int rows,std::string* failure) {
    auto reject=[&](const char* reason){if (failure) *failure=reason;return false;};
    const int h=height*rows;
    if (!printed_cm0_ok(g,w,rows)) return reject("printed_cm0");
    std::vector<Box> stripes;
    for (const auto& b:g.boxes) {
        if ((b.layer==31 || b.layer==32) &&
            (b.left<0 || b.right>w || b.bottom<0 || b.top>h)) return reject("metal_boundary");
        if (b.layer==31) stripes.push_back(b);
    }
    // The raw router can contribute several overlapping M1 pads.
    std::sort(stripes.begin(),stripes.end(),[](Box a,Box b){
        return std::tie(a.left,a.right,a.mask,a.bottom)<std::tie(b.left,b.right,b.mask,b.bottom);
    });
    std::vector<Box> merged;
    for (auto b:stripes) {
        if (!merged.empty() && merged.back().left==b.left && merged.back().mask==b.mask &&
            merged.back().right==b.right && merged.back().top>=b.bottom)
            merged.back().top=std::max(b.top,merged.back().top);
        else merged.push_back(b);
    }
    for (auto a:merged) {
        if (a.top-a.bottom<240 || !legal_m1_length(a.top-a.bottom)) return reject("m1_length");
        for (auto b:merged) {
            if (a.left==b.left && a.top<b.bottom && b.bottom-a.top<240) return reject("m1_tip_spacing");
        }
    }
    std::vector<std::pair<Box,const Box*>> via_pads;
    std::vector<Via0Interval> holes;
    for (auto cut:g.boxes) if ((cut.layer==159 || cut.layer==51) && cut.mask==250) {
        auto pad=std::find_if(merged.begin(),merged.end(),[&](Box b){
            const int side=cut.layer==159 ? 12:17; // 37 nm stripe, 20 nm square, up to 2.5 nm VIA0 bias
            return cut.right-cut.left==40 && cut.top-cut.bottom==40 && b.right-b.left==74 &&
                   b.left+side<=cut.left && cut.right+side<=b.right && b.bottom+60<=cut.bottom && cut.top+60<=b.top;
        });
        if (pad==merged.end()) return reject("via_m1_enclosure");
        if (cut.layer==159) {
            for (auto [other,cover]:via_pads) {
                if (!track_conflict(cut,other,NetRelation::Different,&*pad,cover)) continue;
                if (track_conflict(cut,other,NetRelation::Same,&*pad,cover)) return reject("via0_pair_spacing");
                if (&*pad!=cover) {
                    // On the H240 lattice the remaining same-net exception
                    // is a facing pair on the same M0 track. At <42 nm edge
                    // spacing a 24 nm CM0 cannot fit with two 9 nm clearances.
                    // Check continuity on the actual grating, even on M3+ trees.
                    int axis=cy(cut),lo=std::min(cut.left,other.left),hi=std::max(cut.right,other.right);
                    int mask=m0_mask(local_track((axis-40)/40));
                    if (axis!=cy(other) || std::none_of(g.boxes.begin(),g.boxes.end(),[&](Box metal) {
                        return metal.layer==180 && metal.mask==mask && metal.left<=lo && hi<=metal.right &&
                               metal.bottom<axis && axis<metal.top;
                    })) return reject("via0_m0_continuity");
                    for (auto c:g.boxes) if (c.layer==180 && c.mask==mask-146 && c.left<hi && c.right>lo &&
                        c.bottom<axis && axis<c.top) return reject("via0_intervening_cm0");
                }
            }
            via_pads.emplace_back(cut,&*pad);
            holes.push_back({cx(cut),cx(cut),cy(cut)});
            int delta=std::abs(cx(cut)-pitch*((cx(cut)+pitch/2)/pitch));
            if (delta!=0 && delta!=5) return reject("via0_grid_bias");
            for (auto c:g.boxes) if (c.layer==180 && (c.mask==109 || c.mask==110) &&
                c.bottom<cy(cut) && cy(cut)<c.top) {
                int t=local_track((cy(cut)-40)/40);
                if (c.mask==m0_mask(t)-146 && std::abs(cx(cut)-cx(c))<62) return reject("via0_cut_spacing");
            }
        }
    }
    return via0_pattern_conflict(holes).empty() || reject("via0_pattern");
}
// All candidate stem ends on one M1 axis see the same VIA1 and M2
// obstacles. Query the full column once. The only remaining dependence
// on the ends is enclosure of each access point by 80 half-nm.
namespace {
class StemWindows {
    std::vector<int> sites;
public:
    StemWindows(bool pin,const RowGeometry& g,Box stem,int w,int h) {
        if (!pin) return;
        stem.bottom=0;
        stem.top=h;
        sites=access_sites(g,stem,w,h);
    }
    size_t count(const Box& b) const {
        if (b.top-b.bottom<160) return 0;
        const auto first=std::lower_bound(sites.begin(),sites.end(),b.bottom+80);
        return std::upper_bound(first,sites.end(),b.top-80)-first;
    }
};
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
    bool recessed=false;
    for (int r=0;r<rows;++r) for (int band:{64,340}) {
        const auto [left,right]=od_edge_setbacks(g,w,r*height+band);
        recessed|=left==recessed_od || right==recessed_od;
    }
    for (auto& stem:stems) {
        bool pin=false;
        int required_lo=h,required_hi=0;
        for (const auto& l:g.labels) if (l.layer==202 && l.type==31 && covers(stem,l.x,l.y)) {
            pin=true;required_lo=std::min(required_lo,l.y);required_hi=std::max(required_hi,l.y);
        }
        bool has_cut=false;
        for (const auto& via:g.boxes) if ((via.layer==159 || via.layer==51) && via.mask==250 && covers(stem,cx(via),cy(via))) {
            has_cut=true;
            required_lo=std::min(required_lo,cy(via)-80);required_hi=std::max(required_hi,cy(via)+80);
        }
        if (required_lo>required_hi || required_lo<0 || required_hi>h) continue; // exterior PG
        // Base-library 37 nm M1 stripes terminate at 30+40k nm below
        // and 10+40k nm above. Prefer these fill-compatible ends when
        // they enclose the routed vias and still offer two pin landings.
        // Compare printed lengths before displacement. Prefer preserving
        // all existing pin windows. If that is impossible the ordinary
        // two-window legalization is still available.
        const StemWindows domain(pin,g,stem,w,h);
        const size_t windows=domain.count(stem);
        using Rank=std::tuple<bool,int,int,int>;
        std::optional<Rank> best;
        Box replacement=stem;
        for (int lo=0;lo<=required_lo;lo+=20) for (int hi=std::max(lo+240,((required_hi+19)/20)*20);hi<=h;hi+=20) {
            if (!legal_m1_length(hi-lo)) continue;
            Box option{31,stem.mask,stem.left,lo,stem.right,hi};
            int off_grid=int(lo%80!=60)+int(hi%80!=20);
            // A label alone does not define the full reach of a pin.
            // Without a routed cut keep the original displacement preference.
            Rank cost{false,recessed || has_cut ? off_grid : 0,has_cut ? hi-lo : 0,
                      std::abs(stem.bottom-lo)+std::abs(stem.top-hi)};
            if (best && cost>=*best) continue;
            if (pin) {
                const size_t available=domain.count(option);
                if (available<2) continue;
                std::get<0>(cost)=available<windows;
                if (best && cost>=*best) continue;
            }
            if (std::any_of(stems.begin(),stems.end(),[&](const Box& s){return &s!=&stem && track_conflict(option,s);})) continue;
            best=cost;replacement=option;
        }
        stem=replacement;
    }
    g.boxes.insert(g.boxes.end(),stems.begin(),stems.end());
    return g;
}

// Retry an entire column at once. The first pass may have left a pair
// of short pads which each prevent the other from growing. Freeze every
// cut and label and all upper metals, including trees above M2. For a
// fixed order the earliest feasible top leaves maximum space for the
// suffix. Adjacent axes are a pitch apart and checked again on output.
std::optional<RowGeometry> pack_column_stems(const RowGeometry& shaped,int w,int rows) {
    auto g=shaped;
    std::map<int,std::vector<Box*>> columns;
    for (auto& b:g.boxes) if (b.layer==31) columns[cx(b)].push_back(&b);
    const int h=height*rows;
    bool changed=false;
    for (auto& [axis,col]:columns) {
        std::sort(col.begin(),col.end(),[](auto a,auto b){return a->bottom<b->bottom;});
        bool legal=true;
        int floor=0;
        for (auto stem:col) {
            int length=stem->top-stem->bottom;
            legal &= stem->bottom>=floor && length>=240 && legal_m1_length(length);
            floor=stem->top+240;
        }
        if (legal) continue;
        floor=0;
        for (auto stem:col) {
            int low=h,high=0;
            bool pin=false;
            for (const auto& v:shaped.boxes) if ((v.layer==159 || v.layer==51) &&
                    v.mask==250 && covers(*stem,cx(v),cy(v))) {
                low=std::min(low,cy(v)-80);
                high=std::max(high,cy(v)+80);
            }
            for (const auto& l:shaped.labels) if (l.layer==202 && l.type==31 && covers(*stem,l.x,l.y)) {
                pin=true;
                low=std::min(low,l.y-1);
                high=std::max(high,l.y+1);
            }
            if (high<low) {
                if (stem->bottom<floor) return {};
                floor=stem->top+240;
                continue;
            }
            const StemWindows domain(pin,shaped,*stem,w,h);
            bool placed=false;
            for (int hi=std::max(floor+240,((high+19)/20)*20);hi<=h && !placed;hi+=20) {
                for (int lo=std::min(hi-240,low/20*20);lo>=floor && low>=0;lo-=20) {
                    if (!legal_m1_length(hi-lo)) continue;
                    Box option=*stem;
                    option.bottom=lo;option.top=hi;
                    if (pin && domain.count(option)<2) continue;
                    *stem=option;
                    floor=hi+240;
                    changed=placed=true;
                    break;
                }
            }
            if (!placed) return {};
        }
    }
    if (!changed) return {};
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
                for (int k:access_sites(g,b,w,h)) sites.emplace(b.layer,b.layer==31?cx(b):k,b.layer==31?k:cy(b));
            }
        if (sites.size()<2) {
            failure="pin="+name+" available="+std::to_string(sites.size())+" required=2 axes_nm="+axes;
            return false;
        }
        evidence+=" pin="+name+" access_xy_nm=";
        for (auto [level,px,py]:sites) evidence+="("+std::to_string(px/2)+","+std::to_string(py/2)+")";
    }
    failure=std::move(evidence);
    return true;
}

// Move M1 stems and CM0 cuts while preserving the order of all contacted
// M0 segments. A VIA1 anchors its stem at the original M2 connection.
std::optional<RowGeometry> legalize_single_row_stems(const RowGeometry& original,const Cell& cell,int w,const std::vector<NetRoute>& routes) {
    Conductors wires;
    if (!wires.read(original,w,1,true)) return {};
    // A contact fixes the order of M0 segments, but its nearest cut may
    // slide. Retain each segment separately even for repeated net names.
    std::map<int,NetRoute> segments;
    std::map<int,std::pair<int,int>> bounds;
    for (int seg:wires.tracks[0]) bounds[seg]={w,0};
    for (const auto& net:routes) for (auto pt:net.terminals) {
        int seg=wires.hit(0,x(pt.col),y(pt.y/18));
        if (seg<0) return {};
        pt.z=1;
        segments[seg].edges.emplace_back(pt,pt);
        auto& [lo,hi]=bounds.at(seg);
        lo=std::min(lo,x(pt.col));hi=std::max(hi,x(pt.col));
    }
    RowGeometry base;
    std::vector<Box> fixed;
    for (auto b:original.boxes) {
        if (b.layer==159 || b.layer==31) continue;
        if (b.layer==180 && (b.mask==109 || b.mask==110 || b.mask==165 || b.mask==166) &&
            cx(b)>0 && cx(b)<w) continue;
        if (b.layer==32 || (b.layer==51 && b.mask!=250)) {
            for (auto other:fixed) if (track_conflict(b,other)) return {};
            fixed.push_back(b);
        }
        base.boxes.push_back(b);
    }
    for (auto l:original.labels) if (l.layer!=202 || l.type!=31) base.labels.push_back(l);

    struct Option {Box stripe;std::vector<Box> cuts;};
    std::map<int,std::vector<Option>> options;
    for (int i:wires.tracks[1]) {
        auto stem=wires.boxes[i];
        bool anchored=false;
        for (const auto& entry:wires.upper) anchored|=entry.second.count(i)!=0;
        const int axis=cx(stem);
        auto& choices=options[i];
        for (int at=pitch;at<w;at+=pitch) {
            if (anchored && at!=axis) continue;
            Option option{{31,m1_mask(2*(at/pitch-1)),at-37,0,at+37,height},{}};
            bool legal=true;
            for (int seg:wires.lower[i]) {
                const auto& b=wires.boxes[seg];
                int x=at,y=cy(b);
                for (int other:wires.tracks[0]) {
                    const auto& line=wires.boxes[other];
                    if (cy(line)!=y || other==seg) continue;
                    if ((line.right<=b.left && at<bounds[other].second+pitch) ||
                        (line.left>=b.right && at>bounds[other].first-pitch)) legal=false;
                }
                if (!legal) break;
                Box cut{159,250,x-20,y-20,x+20,y+20};
                for (const auto& prior:option.cuts)
                    if (track_conflict(cut,prior,NetRelation::Same,&option.stripe,&option.stripe)) legal=false;
                option.cuts.push_back(cut);
            }
            if (legal) choices.push_back(std::move(option));
        }
        if (choices.empty()) return {};
        std::stable_sort(choices.begin(),choices.end(),[&](const auto& a,const auto& b){
            return std::abs(cx(a.stripe)-axis)<std::abs(cx(b.stripe)-axis);
        });
    }
    auto order=wires.tracks[1];
    std::stable_sort(order.begin(),order.end(),[&](int a,int b){return options[a].size()<options[b].size();});
    std::vector<const Option*> selected;
    unsigned explored=0;
    std::optional<RowGeometry> result;
    auto search=[&](auto&& self,size_t depth)->bool {
        if (++explored>16000) return true;
        if (depth==order.size()) {
            auto g=base;
            auto owners=segments;
            auto limits=bounds;
            CutPlan cuts;
            for (size_t j=0;j<depth;++j) {
                int at=cx(selected[j]->stripe),col=2*(at/pitch-1);
                for (int seg:wires.lower[order[j]]) {
                    int track=(cy(wires.boxes[seg])-40)/40;
                    Point via{28*col,18*track,2,col};
                    owners[seg].edges.emplace_back(via,via);
                    auto& [lo,hi]=limits.at(seg);
                    lo=std::min(lo,at);hi=std::max(hi,at);
                }
            }
            std::map<int,int> end;
            std::vector<const NetRoute*> patterns;
            for (auto& [seg,net]:owners) {
                net.name=std::to_string(wires.root(seg));
                int& last=end[cy(wires.boxes[seg])];
                if (limits[seg].first<last+pitch) return false;
                last=limits[seg].second;
                patterns.push_back(&net);
            }
            cuts=native_cuts(patterns,w);
            if (cuts.violations) return false;
            draw_internal_cuts(g,cuts);
            std::vector<std::pair<Box,size_t>> printed;
            for (size_t j=0;j<depth;++j) {
                const auto& o=*selected[j];
                g.boxes.push_back(o.stripe);
                for (auto cut:o.cuts) {
                    int shift=cuts.via_shift(2*(cx(o.stripe)/pitch-1),(cy(cut)-40)/40);
                    cut.left+=shift;cut.right+=shift;
                    for (const auto& [v,k]:printed) {
                        auto relation=wires.root(order[j])==wires.root(order[k]) ? NetRelation::Same:NetRelation::Different;
                        if (track_conflict(cut,v,relation,&o.stripe,&selected[k]->stripe)) return false;
                    }
                    printed.emplace_back(cut,j);
                    g.boxes.push_back(cut);
                }
                auto port=wires.pins.find(wires.root(order[j]));
                if (port!=wires.pins.end()) g.text(202,port->second,cx(o.stripe),height/2,31);
            }
            // Trim M1 to the shortest legal interval enclosing its actual
            // cuts. Port stems additionally retain the two landing windows.
            for (auto& stem:g.boxes) if (stem.layer==31) {
                int lo=height,hi=0;
                for (auto cut:g.boxes) if ((cut.layer==159 || cut.layer==51) && cut.mask==250 &&
                    cut.left>=stem.left && cut.right<=stem.right) {
                    lo=std::min(lo,cy(cut));hi=std::max(hi,cy(cut));
                }
                if (lo>hi) return false;
                std::tie(stem.bottom,stem.top)=m1_interval(lo,hi,lo,hi);
                for (auto& l:g.labels) if (l.layer==202 && l.type==31 && l.x==cx(stem)) l.y=cy(stem);
            }
            g=shape_pin_stems(g,w,1);
            std::string evidence;
            if (!native_metal_edges_ok(g,w,1) || !pin_windows(g,cell,w,1,evidence)) return false;
            // Re-extract cut M0, both vias and upper metal. Every terminal
            // must still reach the correct component after moving its stem.
            Conductors check;
            if (!check.read(g,w,1,true)) return false;
            auto names=check.pins;
            for (const auto& n:routes) {
                int owner=-1;
                for (auto pt:n.terminals) {
                    int segment=check.hit(0,x(pt.col),y(pt.y/18));
                    if (segment<0) return false;
                    int root=check.root(segment);
                    if (check.supplies.count(root) || (owner>=0 && root!=owner)) return false;
                    owner=root;
                }
                if (owner<0 || (n.pin.z>=0 && (!names.count(owner) || names.at(owner)!=n.name))) return false;
                auto [prior,inserted]=names.emplace(owner,n.name);
                if (!inserted && prior->second!=n.name) return false;
            }
            result=std::move(g);
            return true;
        }
        int id=order[depth];
        for (const auto& candidate:options[id]) {
            bool legal=true;
            for (size_t j=0;j<depth && legal;++j) {
                auto& previous=*selected[j];
                if (track_conflict(candidate.stripe,previous.stripe)) {legal=false;break;}
                auto relation=wires.root(id)==wires.root(order[j]) ? NetRelation::Same:NetRelation::Different;
                for (auto a:candidate.cuts) for (auto b:previous.cuts)
                    if (std::none_of(via0_shifts.begin(),via0_shifts.end(),[&](int da){
                        auto va=a;va.left+=da;va.right+=da;
                        for (int db:via0_shifts) {
                            auto vb=b;vb.left+=db;vb.right+=db;
                            if (!track_conflict(va,vb,relation,&candidate.stripe,&previous.stripe)) return true;
                        }
                        return false;
                    })) legal=false;
            }
            if (!legal) continue;
            selected.push_back(&candidate);
            if (self(self,depth+1)) return true;
            selected.pop_back();
        }
        return false;
    };
    search(search,0);
    return result;
}

std::optional<RowGeometry> legalize_row_access(const RowGeometry& original,int w,int rows,
                                               Clock::time_point deadline,unsigned seed,std::string* failure) {
    auto reject=[&](const char* reason)->std::optional<RowGeometry> {
        if (failure) *failure=reason;
        return {};
    };
    if (Clock::now()>=deadline) return reject("access_deadline");
    Conductors wires;
    const int h=rows*height;
    if (!wires.read(original,w,rows)) return reject("input_conductors");
    if (wires.pins.empty()) return reject("no_pin_components");
    auto& b=wires.boxes;
    std::map<int,std::set<int>> trunks;
    std::set<int> exported;
    for (auto& [j,stems]:wires.upper) if (stems.size()>1) {
        trunks[j]=stems;exported.insert(wires.root(j));
    }
    // A real M2 port removes the need for the outside router to drop a
    // VIA1 beside an internal jumper. Use the longest available stem.
    for (const auto& [net,name]:wires.pins) if (!exported.count(net)) {
        int best=-1;
        int score=-1;
        for (int i:wires.tracks[1]) if (wires.root(i)==net) {
            int rank=b[i].top-b[i].bottom;
            if (rank>score) {best=i;score=rank;}
        }
        if (best<0) return reject("no_port_stem");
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
        if (allowed.empty()) return reject("no_stem_landing");
        if (Clock::now()>=deadline) return reject("access_deadline");
        sat.add(z3::mk_or(allowed));
        if (wires.supplies.count(wires.root(i))) {sat.add(x==cx(b[i]));sat.add(lo==b[i].bottom);sat.add(hi==b[i].top);}
        else {
            sat.add(lo>=0 && hi<=h);
            sat.add(hi-lo==200 || hi-lo==240 || hi-lo==280 || hi-lo>=360);
            // Square VIA0 has 10 nm half-size and requires another
            // 30 nm on both M1 ends (H240.M1.EN.1).
            for (int a:landings) {sat.add(lo<=cy(b[a])-80);sat.add(hi>=cy(b[a])+80);}
        }
        for (const auto& [id,other]:stems) {
            sat.add(x!=other.x || hi+240<=other.bottom || other.top+240<=lo);
        }
        stems.emplace(i,Stem{std::move(sites),x,lo,hi});
    }
    std::map<int,Bar> bars;
    for (auto& [j,ids]:trunks) {
        auto k=integer("y",j),left=integer("l",j),right=integer("r",j);
        sat.add(k>=1 && k<h/80-1);
        sat.add(left>=0 && right<=w && right-left>=368);
        auto y=40+80*k;
        if (Clock::now()>=deadline) return reject("access_deadline");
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
            }
        }
        bars.emplace(j,Bar{ids,k,left,right});
    }
    // VIA0 may move 2.5 nm off the column center next to an M0 cut.
    auto contact_x=[&](int segment,int x){return x<b[segment].left+38 ? x+5 : x>b[segment].right-38 ? x-5 : x;};
    std::map<std::pair<int,int>,int> landing_y;
    for (const auto& cut:original.boxes) if (cut.layer==159 && cut.mask==250) {
        int lo=wires.hit(0,cx(cut),cy(cut)),hi=wires.hit(1,cx(cut),cy(cut));
        if (lo<0 || hi<0) return reject("via0_conductor_hit");
        landing_y[{hi,lo}]=cy(cut);
    }
    for (;;) {
        auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-Clock::now()).count();
        if (ms<1) return reject("access_deadline");
        if (deadline!=Clock::time_point::max()) sat.set("timeout",static_cast<unsigned>(ms));
        auto status=sat.check();
        if (status!=z3::sat) return reject(status==z3::unsat ? "stem_constraints_unsat" : "stem_solver_unknown");
        auto model=sat.get_model();
        auto value=[&](const z3::expr& e){return model.eval(e,true).get_numeral_int();};
        std::map<XY,int> vias;
        for (auto& [i,a]:stems) for (int seg:wires.lower[i])
            vias[{contact_x(seg,value(a.x)),landing_y.at({i,seg})}]=i;
        auto cluster=cluster_owners(vias);
        if (!cluster.empty()) {
            z3::expr_vector different(ctx);
            for (int i:cluster) different.push_back(stems.at(i).x!=value(stems.at(i).x));
            sat.add(z3::mk_or(different));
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
        if (!updated.read(g,w,rows)) return reject("updated_conductors");
        for (int level:{1,2}) for (int a:updated.tracks[level]) for (int b:updated.tracks[level]) {
            if (a>=b || updated.root(a)==updated.root(b)) continue;
            if (track_conflict(updated.boxes[a],updated.boxes[b])) return reject("foreign_track_spacing");
        }
        std::vector<Box> cuts;
        for (const auto& box:g.boxes) {
            if (box.layer!=51 || box.mask==250) continue;
            for (const auto& other:cuts) if (track_conflict(box,other)) return reject("via1_spacing");
            cuts.push_back(box);
        }
        g=shape_pin_stems(g,w,rows);
        if (!native_metal_edges_ok(g,w,rows,failure)) return {};
        return g;
    }
}
}
