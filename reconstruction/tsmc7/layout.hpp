#pragma once
#include "cuts.hpp"
#include "access.hpp"
#include "pin_access.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

namespace stdgen::n7 {
inline bool rail(const std::string& net) { return net=="VDD" || net=="VSS"; }

inline std::map<int,std::string> stripe(const std::vector<Placed>& devices) {
    std::map<int,std::string> columns;
    for (const auto& device : devices) {
        const auto& f=device.fet;
        const std::string nets[]={device.flipped ? f.source : f.drain, f.gate,
                                  device.flipped ? f.drain : f.source};
        for (int i=0;i<3;++i) {
            auto [it,added]=columns.emplace(device.x+i,nets[i]);
            if (!added && it->second!=nets[i]) throw std::runtime_error("H240 diffusion sharing conflict");
        }
    }
    return columns;
}

template<class Writer> void routing_owner(Writer&,const std::string&) {}

template<class Writer>
void draw(Writer& g,const Placement& p,const std::vector<NetRoute>& routes,
          const CutPlan* resolved=nullptr) {
    const auto n=stripe(p.n), upper=stripe(p.p);
    const int w=width(p);
    g.box(108,0,0,0,w,height);
    g.box(250,28,0,0,w,height);
    g.box(17,17,0,0,w,height);
    g.box(3,0,0,height/2,w,height);
    for (int layer:{23,26}) g.box(layer,0,0,0,w,height/2);
    for (int layer:{24,25}) g.box(layer,0,0,height/2,w,height);
    // One OD rectangle per diffusion-sharing run. Every island terminates
    // in its own PODE, including islands inside the cell.
    for (bool high : {false,true}) {
        const auto& columns = high ? upper : n;
        const int base = high ? 340 : 64;
        for (auto it=columns.begin(); it!=columns.end();) {
            const int first=it->first;
            int last=first;
            ++it;
            while (it!=columns.end() && it->first==last+1) last=(it++)->first;
            g.box(6,0,x(first)-65,base,x(last)+65,base+76);
            for (int gate : {x(first)-57,x(last)+57})
                g.box(206,28,gate-8,base,gate+8,base+76);
        }
    }
    for (const auto* row : {&p.n,&p.p}) {
        bool high=row==&p.p;
        for (int gate:RailGateRuns(*row).straps)
            g.box(84,2,x(gate-1),high ? 374 : 62,x(gate+1),high ? 418 : 106);
    }
    if (p.bridge_source_n>=0) {
        for (bool high:{false,true}) {
            int a=x(high ? p.bridge_source_p : p.bridge_source_n),b=x(p.md_bridge);
            if (a==b) continue;
            g.box(84,2,std::min(a,b),high ? 374 : 62,std::max(a,b),high ? 418 : 106);
        }
    }
    auto gate_n=n,gate_p=upper;
    for (int top=0;top<2;++top) if (p.gap_strap[top]>=0) {
        int c=p.gap_strap[top];
        auto& band=top ? gate_p : gate_n;
        for (int gate:{c-1,c+1}) band[gate]=band.at(c-2);
        g.box(84,2,x(c-2),top ? 374 : 62,x(c+2),top ? 418 : 106);
    }
    std::map<int,int> gate_tracks;
    for (const auto& net:routes) for (auto pt:net.terminals)
        if (pt.col%2) gate_tracks[pt.col]=pt.y/18;
    for (const auto& [c,net]:gate_n) if (c%2 && gate_p.count(c) && gate_p.at(c)!=net) {
        // CELL.MP.S.5.10 requires 10 nm from a gate contact to its cut.
        int center=height/2;
        if (gate_tracks.count(c)) center+=(gate_tracks.at(c)==4 ? 16 : -16);
        g.box(17,11,x(c)-57,center-16,x(c)+57,center+16);
    }
    for (int gate=57;gate<w;gate+=pitch) g.box(17,0,gate-8,0,gate+8,height);
    for (int edge:{0,height}) {
        g.box(17,11,0,edge-16,w,edge+16);
        g.box(98,1,0,edge-60,w,edge+60);
    }
    for (int cx=pitch;cx<w;cx+=pitch) g.box(84,0,cx-24,0,cx+24,height);
    for (int cx:{0,w}) g.box(84,160,cx-57,144,cx+57,336);
    std::vector<const NetRoute*> owners;
    for (const auto& net:routes) owners.push_back(&net);
    if (p.plan_contacts) {
        auto window=contact_window(owners,last_column(p),p.md_bridge);
        for (size_t i=0;i<window.sites.size();) {
            size_t end=i+1;
            int state=window.sites[i];
            while (end<window.sites.size() && window.sites[end]==state) ++end;
            if (state!=3) g.box(84,20,x(i*2)-pitch/2,state==1 ? 224 : 144,
                               x((end-1)*2)+pitch/2,state==2 ? 256 : 336);
            i=end;
        }
    } else if (p.inner_access_col < 0) {
        g.box(84,20,57,144,w-57,336);
    } else {
        const auto [first,last]=inner_columns(p);
        const int left=x(first)-pitch/2, right=x(last)+pitch/2;
        if (left>57) g.box(84,20,57,144,left,336);
        g.box(84,20,left,p.inner_access_track==4 ? 224 : 144,
              right,p.inner_access_track==6 ? 256 : 336);
        if (right<w-57) g.box(84,20,right,144,w-57,336);
    }

    for (bool high:{false,true}) {
        const auto& columns=high ? upper : n;
        std::set<int> strapped_to_left;
        for (int gate:RailGateRuns(high ? p.p : p.n).straps) strapped_to_left.insert(gate+1);
        int start=-1;
        for (int cx=0;cx<=w+pitch;cx+=pitch) {
            const int col=2*(cx/pitch-1);
            const bool tied=!strapped_to_left.count(col) && columns.count(col) && columns.at(col)==(high ? "VDD" : "VSS");
            if (tied) {
                const int cy=high ? 446 : 34;
                g.box(179,270,cx-20,cy-20,cx+20,cy+20);
                g.box(179,274,cx-20,high ? 426 : -54,cx+20,high ? 534 : 54);
            }
            if (cx<=w && !tied) {
                if (start<0) start=cx;
            } else if (start>=0) {
                g.box(84,20,start-57,high ? 420 : -10,cx-57,high ? 490 : 60);
                start=-1;
            }
        }
    }

    // Draw the dense M0 grating. Split each track between consecutive different
    // route owners; internal nets shared by diffusion alone need no metal contact.
    for (int track:{2,4,6,8})
        g.box(180,m0_mask(track),0,y(track)-20,w,y(track)+20);
    g.box(180,255,0,-60,w,60);
    g.box(180,256,0,420,w,540);
    for (int cx:{0,w}) {
        for (int dt:{109,165}) g.box(180,dt,cx-24,120,cx+24,440);
        for (int dt:{110,166}) g.box(180,dt,cx-24,40,cx+24,360);
    }
    auto cuts=resolved ? *resolved : plan_cuts(owners,w,p.flexible_contacts);
    const bool aligned=p.metal_style==H240MetalStyle::TrackAligned;
    const TopMetal m2(routes,aligned ? w : 0);
    const auto& jump_tracks=m2.tracks;
    for (const auto& net:routes) {
        routing_owner(g,net.pin.z==3 ? net.name : std::string{});
        std::map<int,std::set<int>> vertical, upper_metal;
        std::set<std::pair<int,int>> via1;
        std::set<std::pair<int,int>> vias;
        for (const auto& [a,b]:net.edges) for (const auto& pt:{a,b}) {
            const int track=pt.y/18;
            if (pt.z==2) vias.emplace(pt.col,track);
            else if (pt.z==3) vertical[pt.col].insert(y(track));
            else if (pt.z==4) via1.emplace(pt.col,track);
            else if (pt.z==5) upper_metal[track].insert(x(pt.col));
        }
        for (const auto& pt:net.terminals) {
            const int cx=x(pt.col),cy=y(pt.y/18);
            if (pt.col%2) {
                g.box(84,2,cx-20,cy-20,cx+20,cy+20);
                bool vd=std::binary_search(p.gate_vd_columns.begin(),p.gate_vd_columns.end(),pt.col);
                g.box(179,vd ? 250 : 270,cx-16,cy-16,cx+16,cy+16);
            } else {
                constexpr int half=16; // 16 nm signal VD next to a diagonal gate contact
                auto site=std::make_pair(pt.col,pt.y/18);
                bool vg=p.diffusion_vg_site==site || std::binary_search(p.diffusion_vg_sites.begin(),p.diffusion_vg_sites.end(),site);
                g.box(179,vg ? 270 : 250,cx-half,cy-half,cx+half,cy+half);
            }
        }
        for (auto [col,track]:vias) {
            const int center=x(col)+((resolved || p.flexible_contacts) ? cuts.via_shift(col,track) : 0);
            g.box(159,250,center-20,y(track)-20,center+20,y(track)+20);
        }
        for (auto [col,track] : via1) {
            int native=p.narrow_m2_tracks ? y(track)+40 : jump_y(track,jump_tracks);
            int center=p.isolated_m2_y ? p.isolated_m2_y : native;
            vertical[col].insert(native);
            for (int dt : {250,m1_mask(col)})
                g.box(51,dt,x(col)-20,center-20,x(col)+20,center+20);
        }
        for (const auto& [track,xs] : upper_metal) {
            auto bar=jumper(track,*xs.begin(),*xs.rbegin(),jump_tracks);
            if (aligned) bar=align_tips(bar,w);
            if (p.isolated_m2_y) {
                bar.cy=p.isolated_m2_y;
                bar.mask=m2_track_mask(bar.cy);
            }
            int half=p.narrow_m2_tracks ? 20 : 40;
            if (p.narrow_m2_tracks) {
                // Place 20 nm wide horizontal bars on the same mask phase
                // as the cell access tracks. Keep at least 0.00368 um².
                bar.cy=y(track)+40;
                bar.mask=(track/2)%2 ? 255 : 256;
                int extra=std::max(0,368-(bar.right-bar.left));
                bar.left-=extra/2;
                bar.right+=extra-extra/2;
                if (net.pin.z==3) g.text(202,net.name,(bar.left+bar.right)/2,bar.cy,32);
            }
            g.box(32,bar.mask,bar.left,bar.cy-half,bar.right,bar.cy+half);
        }
        for (const auto& [col,ys]:vertical) {
            const int lo=*ys.begin(),hi=*ys.rbegin();
            const auto first_via=via1.lower_bound({col,0});
            const bool has_via1=first_via!=via1.end() && first_via->first==col;
            const int margin=lo==hi ? 100 : has_via1 ? 80 : 60;
            int bottom=std::max(40,lo-margin),top=std::min(height-40,hi+margin);
            if (p.m2_jumps || p.metal_style!=H240MetalStyle::Compact) {
                int via_lo=height+80,via_hi=-80;
                for (auto it=first_via;it!=via1.end() && it->first==col;++it) {
                    int cy=p.narrow_m2_tracks ? y(it->second)+40 : jump_y(it->second,jump_tracks);
                    via_lo=std::min(via_lo,cy); via_hi=std::max(via_hi,cy);
                }
                if (p.metal_style!=H240MetalStyle::Compact && net.pin.z==3 && net.pin.col==col) {
                    auto pin=legalize_port(x(col),lo,hi,via_lo,via_hi,m2,w);
                    bottom=pin.bottom;top=pin.top;
                } else std::tie(bottom,top)=m1_interval(lo,hi,via_lo,via_hi);
            }
            if (p.isolated_m2_y && has_via1) {
                // Retain all native M0/M1 landings and 30 nm of M1 beyond
                // each 20 nm VIA1 cut on the relocated jumper.
                bottom=std::min(bottom,p.isolated_m2_y-80);
                top=std::max(top,p.isolated_m2_y+80);
            }
            if (p.narrow_m2_tracks) {
                int first=height,last=0;
                for (auto it=vias.lower_bound({col,0});it!=vias.end() && it->first==col;++it) {
                    int cy=y(it->second)+40;
                    first=std::min(first,cy);last=std::max(last,cy);
                }
                for (auto it=first_via;it!=via1.end() && it->first==col;++it) {
                    int cy=y(it->second)+40;
                    first=std::min(first,cy);last=std::max(last,cy);
                }
                // Keep the M1 ends inside the row, enclose each via and
                // meet the minimum M1 area on a 37 nm wide spine.
                if (first<=last) {
                    auto best=std::make_tuple(height+1,0,0);
                    // Reserve at least 15 nm per side for the trim
                    // between M1 spines belonging to two reflected cells.
                    for (int a:{30,40,80,120}) for (int b:{320,360,400,440,450})
                        if (b-a>=240 && a<=first-50 && b>=last+50)
                            best=std::min(best,std::make_tuple(b-a,a,b));
                    if (std::get<0>(best)<=height)
                        std::tie(std::ignore,bottom,top)=best;
                }
            }
            g.box(31,m1_mask(col),x(col)-37,bottom,x(col)+37,top);
            if (net.pin.z==3 && net.pin.col==col && p.pin_landing.net!=net.name)
                g.text(202,net.name,x(col),(top+bottom)/2,31);
        }
    }
    routing_owner(g,{});
    if (!p.pin_landing.net.empty()) {
        const auto& pin=p.pin_landing;
        const int cx=x(pin.column),low=y(pin.track),mask=m1_mask(pin.column);
        auto [bottom,top]=m1_interval(low,low,height+80,-80);
        bottom=std::min(bottom,pin.cy-80);top=std::max(top,pin.cy+80);
        g.box(159,250,cx-20,low-20,cx+20,low+20);
        g.box(31,mask,cx-37,bottom,cx+37,top);
        for (int dt:{250,mask}) g.box(51,dt,cx-20,pin.cy-20,cx+20,pin.cy+20);
        g.box(32,pin.mask,cx-156,pin.cy-40,cx+156,pin.cy+40);
        g.text(202,pin.net,cx,(top+bottom)/2,31);
        g.text(202,pin.net,cx,pin.cy,32);
    }
    std::map<std::pair<int,int>,std::pair<int,int>> masks;
    for (auto cut:cuts.cuts) {
        auto key=std::make_pair(m0_mask(cut.track)==255 ? 109 : 110,cut.center);
        int cy=y(cut.track);
        auto [it,fresh]=masks.emplace(key,std::make_pair(cy-80,cy+80));
        it->second.first=std::min(it->second.first,cy-80);
        it->second.second=std::max(it->second.second,cy+80);
    }
    for (auto [key,range]:masks) {
        auto [dt,cx]=key;auto [bottom,top]=range;
        g.box(180,dt,cx-24,bottom,cx+24,top);
        if (bottom<=60 || top>=420) g.box(180,dt+56,cx-24,bottom,cx+24,top);
    }
    g.text(202,"VSS",57,0,180);
    g.text(202,"VDD",57,height,180);
    g.text(202,"VBB",171,0,2);
    g.text(202,"VPP",171,height,3);
}
}
