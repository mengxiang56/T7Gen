#pragma once
#include "tech/tsmc7/physical_tracks.hpp"
#include <tuple>
#include <map>
#include <array>
#include <set>

namespace stdgen::n7 {
// Enclose the landings on a legal M1 interval inside this row.
inline std::pair<int,int> m1_interval(int lo,int hi,int via_lo,int via_hi,int min_length=200) {
    int first=std::max(0,std::min(lo-60,via_lo-80));
    int last=std::min(height,std::max(hi+60,via_hi+80));
    auto best=std::make_tuple(height+1,height+1,0,0);
    for (int lower=0;lower<=first;lower+=20)
        for (int upper=height;upper>=last;upper-=20) {
            int length=upper-lower;
            if (length<min_length || !legal_m1_length(length)) continue;
            best=std::min(best,std::make_tuple(length,std::abs(lower+upper-lo-hi),lower,upper));
        }
    return {std::get<2>(best),std::get<3>(best)};
}

struct Jumper { int left,right,cy,mask; };
inline int jump_y(int track,const std::set<int>& tracks) {
    // An isolated broad jumper can use the same 20 + 40*k nm axes
    // as signal access. Multi-lane routing uses its own spacing model.
    if (tracks.size()==1) return y(track);
    bool above=tracks.count(track+2),below=tracks.count(track-2);
    if (above!=below) return y(track)+(above ? -40 : 40);
    return y(track)+(track==2 ? 20 : track==8 ? -20 : 0);
}
inline int m2_track_mask(int cy) {
    if ((cy-40)%80!=0) throw std::logic_error("M2 center off the H240 routing tracks");
    return ((cy-40)/80)%2 ? 256 : 255;
}
inline Jumper jumper(int track,int first,int last,const std::set<int>& tracks,int width,int min_length=312) {
    int span=last-first+160;
    int length=std::max(min_length,span);
    if (length>width) throw std::logic_error("M2 jumper exceeds cell width");
    int left=std::clamp(first-80-(length-span)/2,0,width-length);
    int cy=jump_y(track,tracks);
    return {left,left+length,cy,tracks.size()==1 ? m2_track_mask(cy) : ((track/2)%2 ? 255 : 256)};
}
// On a single isolated jumper the horizontal tips can extend to the M2
// routing grid when the snapped tip fits inside the cell.
inline Jumper align_tips(Jumper bar,int cell_width) {
    constexpr int step=80; // 40 nm, the H240 M2 track pitch
    int left=(bar.left/step)*step;
    int right=((bar.right+step-1)/step)*step;
    bar.left=left;
    if (right<=cell_width) bar.right=right;
    return bar;
}
struct TopMetal {
    std::set<int> tracks;
    std::vector<Jumper> bars;
    std::set<std::pair<int,int>> holes;
    explicit TopMetal(const std::vector<NetRoute>& routes,int width,bool aligned=false) {
        for (const auto& net:routes) for (const auto& [a,b]:net.edges)
            for (const auto& pt:{a,b}) if (pt.z==5) tracks.insert(pt.y/18);
        for (const auto& net:routes) {
            std::map<int,std::set<int>> spans;
            for (const auto& [a,b]:net.edges) for (const auto& pt:{a,b}) {
                if (pt.z==5) spans[pt.y/18].insert(x(pt.col));
                if (pt.z==4) holes.emplace(x(pt.col),jump_y(pt.y/18,tracks));
            }
            for (const auto& [track,xs]:spans) {
                auto bar=jumper(track,*xs.begin(),*xs.rbegin(),tracks,width);
                bars.push_back(aligned ? align_tips(bar,width) : bar);
            }
        }
    }
    // Check the proposed VIA1 and M2 landing against shapes inside the cell.
    bool entry(int px,int cy,int mask,int cell_width) const {
        if (px-80<0 || px+80>cell_width) return false;
        for (auto bar:bars) {
            int dx=std::max(bar.left-(px+80),(px-80)-bar.right);
            int dy=std::abs(cy-bar.cy)-60;
            if (dx<120 && dy<120) return false;
            if (bar.mask==mask && dx<248 && dy<280 && dy!=180) return false;
        }
        for (auto [vx,vy]:holes) {
            int dx=std::max(0,std::abs(px-vx)-40),dy=std::max(0,std::abs(cy-vy)-40);
            if (dx*dx+dy*dy<188*188) return false;
        }
        return true;
    }
};
struct PinWindow {int bottom,top,missing,limited,choices;};
inline PinWindow legalize_port(int px,int lo,int hi,int via_lo,int via_hi,
                               const TopMetal& m2,int cell_width) {
    auto [bottom,top]=m1_interval(lo,hi,via_lo,via_hi);
    PinWindow result{bottom,top,2,0,0};
    std::tuple<int,int,int,int> best{3,3,1000,1000};
    std::array<std::array<bool,2>,6> available{};
    for (int t=0;t<6;++t) for (int phase=0;phase<2;++phase)
        available[t][phase]=m2.entry(px,t*80+40,(t+phase)%2 ? 255 : 256,cell_width);
    // Extend a legal interval only if a real VIA1 landing benefits. A 100 nm
    // pin does not necessarily contain a track with 40 nm end enclosure.
    for (int b=bottom;b>=0;b-=20) for (int e=top;e<=height;e+=20) {
        if (!legal_m1_length(e-b)) continue;
        int n[2]={0,0};
        for (int t=0;t<6;++t) if (t*80+40-b>=80 && e-(t*80+40)>=80)
            for (int phase=0;phase<2;++phase) n[phase]+=available[t][phase];
        int missing=(n[0]==0)+(n[1]==0),limited=(n[0]==1)+(n[1]==1);
        auto quality=std::make_tuple(missing,limited,e-b,std::abs(b+e-lo-hi));
        if (quality<best) {best=quality;result={b,e,missing,limited,n[0]+n[1]};}
    }
    return result;
}
using AccessScore=std::array<int,5>;
inline AccessScore m1_pin_score(const std::vector<NetRoute>& routes,bool aligned) {
    AccessScore score{};
    for (const auto& net:routes) if (net.pin.z==3) {
        int lo=height,hi=0;
        for (const auto& [a,b]:net.edges) for (auto pt:{a,b})
            if (pt.z==3 && pt.col==net.pin.col) {
                lo=std::min(lo,y(pt.y/18));hi=std::max(hi,y(pt.y/18));
            }
        int margin=lo==hi ? 100 : 60;
        int bottom=std::max(0,lo-margin),top=std::min(height,hi+margin);
        if (aligned) std::tie(bottom,top)=m1_interval(lo,hi,height+80,-80);
        int entries=0;
        for (int cy=40;cy<height;cy+=80) entries+=(cy-bottom>=80 && top-cy>=80);
        score[0]+=2*(entries==0);
        score[2]+=2*(entries==1);
        score[4]-=2*entries;
    }
    return score;
}
inline AccessScore escape_score(const std::vector<NetRoute>& routes,int cell_width) {
    TopMetal m2(routes,cell_width);
    AccessScore score{};
    if (m2.bars.empty()) return score;
    for (const auto& net:routes) if (net.pin.z==3) {
        int lo=height,hi=0,via_lo=height+80,via_hi=-80;
        for (const auto& [a,b]:net.edges) for (const auto& pt:{a,b}) {
            if (pt.col!=net.pin.col || pt.z<2 || pt.z>4) continue;
            int cy=pt.z==4 ? jump_y(pt.y/18,m2.tracks) : y(pt.y/18);
            lo=std::min(lo,cy);hi=std::max(hi,cy);
            if (pt.z!=3) {via_lo=std::min(via_lo,cy);via_hi=std::max(via_hi,cy);}
        }
        auto pin=legalize_port(x(net.pin.col),lo,hi,via_lo,via_hi,m2,cell_width);
        score[0]+=pin.missing;score[2]+=pin.limited;score[4]-=pin.choices;
    }
    score[1]=m2.bars.size();
    for (auto bar:m2.bars) score[3]+=bar.right-bar.left;
    return score;
}
}
