#include "multirow.hpp"
#include "grid.hpp"
#include <cmath>
#include <climits>
#include <iostream>
#include <map>
#include <random>
#include <queue>
#include <tuple>

namespace stdgen::n7 {
namespace {
using Rect=Rectangle;
struct Wire { Rect r; std::string net; };
using Wires=std::vector<Wire>;
bool contains(const Rect& b,int x,int y) {
    return b.left<=x && x<=b.right && b.bottom<=y && y<=b.top;
}
bool collides(const Wires& obstacles,const Rect& b,const std::string& net) {
    for (const auto& item:obstacles) {
        const auto& a=item.r;
        if (item.net==net || a.layer!=b.layer) continue;
        int dx=std::max(a.left-b.right,b.left-a.right);
        int dy=std::max(a.bottom-b.top,b.bottom-a.top);
        // Keep a full inter-track gap between conductors of different nets.
        if (dx<40 && dy<40) return true;
    }
    return false;
}
bool direct(const std::string& net,const std::vector<Rect>& pins,Wires& ws) {
    auto join=pins.front();
    for (const auto& p:pins) {
        if (p.left!=join.left || p.right!=join.right || p.mask!=join.mask) return false;
        join.bottom=std::min(join.bottom,p.bottom);
        join.top=std::max(join.top,p.top);
    }
    if (collides(ws,join,net)) return false;
    ws.push_back({join,net});
    return true;
}
Rect via(int l,int dt,int x,int y,int half=20) {
    return {l,dt,x-half,y-half,x+half,y+half};
}
// Route a tree on the actual M1 pin columns. M1/M3 run vertically and
// M2/M4 horizontally. Every proposed edge, pad and via is checked against
// already occupied physical rectangles. Net names on disconnected ports
// alone never establish connectivity.
using Terminals=std::map<int,std::vector<Rect>>;
bool upper_tree(const std::string& net,const Terminals& pins,int w,int h,Wires& wires) {
    const int nx=w/pitch-1,ny=h/40-1;
    if (nx<1 || ny<1 || int64_t(nx)*ny>INT_MAX/5) return false;
    const int plane=nx*ny;
    auto number=[&](int col,int row,int z){return z*plane+row*nx+col;};
    auto access=[&](const std::vector<Rect>& shapes) {
        std::set<int> result;
        for (auto p:shapes) {
            int lo=std::max(1,(p.left+pitch-1)/pitch),hi=std::min(nx,p.right/pitch);
            for (int col=lo;col<=hi;++col) for (int row=0;row<ny;++row) {
                int y=40+40*row;
                if (p.bottom+20<=y && y<=p.top-20)
                    result.insert(number(col-1,row,p.layer-31));
            }
        }
        return result;
    };
    auto edge=[&](int a,int b) {
        std::vector<Rect> out;
        int z=a/plane,t=b/plane;
        int xa=(1+a%nx)*pitch,xb=(1+b%nx)*pitch;
        int ya=40+40*((a%plane)/nx),yb=40+40*((b%plane)/nx);
        auto conductor=[&](int l,int x1,int y1,int x2,int y2) {
            const int masks[]={m1_mask(2*(a%nx)),(ya/80)%2 ? 256:255,(a%nx)%2 ? 316:315,330,360};
            out.push_back({31+l,masks[l],std::max(0,x1),std::max(0,y1),std::min(w,x2),std::min(h,y2)});
        };
        if (z==t) {
            int half=z==0 ? 37 : z>=3 ? 32 : 20;
            conductor(z,std::min(xa,xb)-(z%2 ? 20:half),std::min(ya,yb)-(z%2 ? half:20),
                        std::max(xa,xb)+(z%2 ? 20:half),std::max(ya,yb)+(z%2 ? half:20));
        } else {
            int low=std::min(z,t);
            out.push_back(via(51+low,low==0 ? 250 : low==1 ? 290 : low==2 ? 330 : 350,xa,ya));
            if (low==0) out.push_back(via(51,m1_mask(2*(a%nx)),xa,ya));
            for (int l:{low,low+1}) {
                int across=l==0 ? 37 : l>=3 ? 32:20;
                int hx=l%2 ? 80:across,hy=l%2 ? across:80;
                conductor(l,xa-hx,ya-hy,xa+hx,ya+hy);
            }
        }
        return out;
    };
    std::set<int> tree;
    auto first=access(pins.begin()->second);
    tree.insert(first.begin(),first.end());
    if (tree.empty()) return false;
    for (auto it=std::next(pins.begin());it!=pins.end();++it) {
        auto starts=access(it->second);
        std::vector<int> prev(5*plane,-1),dist(5*plane,INT_MAX);
        using Entry=std::pair<int,int>;
        std::priority_queue<Entry,std::vector<Entry>,std::greater<Entry>> queue;
        for (auto v:starts) {prev[v]=v;dist[v]=0;queue.emplace(0,v);}
        int goal=-1;
        while (!queue.empty()) {
            auto [cost,v]=queue.top();queue.pop();
            if (cost!=dist[v]) continue;
            if (tree.count(v)) {goal=v;break;}
            int z=v/plane,col=v%nx,row=(v%plane)/nx;
            std::vector<int> adj;
            if (z%2) {
                if (col) adj.push_back(v-1);
                if (col+1<nx) adj.push_back(v+1);
            } else {
                if (row) adj.push_back(v-nx);
                if (row+1<ny) adj.push_back(v+nx);
            }
            if (z) adj.push_back(v-plane);
            if (z<4) adj.push_back(v+plane);
            for (auto u:adj) {
                int next=cost+(u/plane!=z ? 7 : z>1 ? 3:2);
                if (next>=dist[u]) continue;
                auto shapes=edge(v,u);
                if (std::any_of(shapes.begin(),shapes.end(),[&](const auto& b){return collides(wires,b,net);})) continue;
                prev[u]=v;dist[u]=next;queue.emplace(next,u);
            }
        }
        if (goal<0) return false;
        for (int v=goal;prev[v]!=v;v=prev[v]) {
            tree.insert(v);
            for (auto box:edge(prev[v],v)) wires.push_back({box,net});
        }
        tree.insert(starts.begin(),starts.end());
    }
    return true;
}
}
bool stitch_rows(RowGeometry& layout,const Cell& cell,int w,int h) {
    Wires existing;
    for (const auto& b:layout.boxes)
        if (b.layer==31 || b.layer==32 || b.layer==51) existing.push_back({b,{}});
    std::map<std::string,Terminals> pins;
    std::map<std::string,Label> pin_labels;
    std::vector<Label> retained;
    for (const auto& l:layout.labels) {
        if (l.type!=31 && l.type!=32 && l.type!=51) {retained.push_back(l);continue;}
        bool hit=false;
        for (auto& item:existing) if (item.r.layer==l.type && contains(item.r,l.x,l.y)) {
            if (!item.net.empty() && item.net!=l.name) return false;
            item.net=l.name;hit=true;
            if (l.type!=51) pins[l.name][l.tile].push_back(item.r);
            if (l.type==31 && !l.access) pin_labels.emplace(l.name,l);
        }
        if (!hit) return false;
    }
    for (const auto& name:cell.pins) if (name!="VDD" && name!="VSS" && name!="VPP" && name!="VBB") {
        auto pos=pin_labels.find(name);
        if (pos==pin_labels.end()) {std::cerr<<"Missing access for "<<name<<"\n";return false;}
        retained.push_back(pos->second);
    }
    Wires seed=existing;
    // Separate rail shapes carrying one supply require a physical tie.
    // Reserve a free M1 column before routing the signal trees.
    for (int phase:{0,1}) {
        int first=phase*height,last=first+((h-first)/(2*height))*2*height;
        if (first==last) continue;
        const std::string supply=phase ? "VDD" : "VSS";
        bool connected=false;
        for (int cx=w-pitch;cx>=pitch;cx-=pitch) {
            int mask=m1_mask(2*(cx/pitch-1));
            Rect bar{31,mask,cx-37,std::max(0,first-60),cx+37,std::min(h,last+60)};
            if (collides(seed,bar,supply)) continue;
            seed.push_back({bar,supply});
            for (int rail=first;rail<=last;rail+=2*height) {
                // A mirrored neighbor must land on the identical cut at the
                // boundary rail. Two inward-offset 20 nm cuts merge to 40 nm.
                seed.push_back({via(159,250,cx,rail),supply});
            }
            connected=true;break;
        }
        if (!connected) return false;
    }
    std::vector<std::string> pending;
    for (const auto& [net,ports]:pins) {
        if (ports.size()<2) continue;
        bool joined=false;
        for (const auto& first:ports.begin()->second) if (first.layer==31) {
            std::vector<Rect> aligned{first};
            for (auto it=std::next(ports.begin()); it!=ports.end();++it) {
                auto match=std::find_if(it->second.begin(),it->second.end(),[&](const auto& p){
                    return p.layer==31 && p.left==first.left && p.mask==first.mask;
                });
                if (match==it->second.end()) break;
                aligned.push_back(*match);
            }
            if (aligned.size()==ports.size() && direct(net,aligned,seed)) {joined=true;break;}
        }
        if (!joined) pending.push_back(net);
    }
    std::stable_sort(pending.begin(),pending.end(),[&](const auto& a,const auto& b){return pins[a].size()>pins[b].size();});
    std::mt19937 random(1);
    for (int trial=0;trial<8;++trial) {
        if (trial) std::shuffle(pending.begin(),pending.end(),random);
        auto ws=seed;
        bool success=true;
        for (const auto& n:pending) if (!upper_tree(n,pins.at(n),w,h,ws)) {if (!trial) std::cerr<<"No upper tree for "<<n<<" of "<<pins.at(n).size()<<" ports\n";success=false;break;}
        if (!success) continue;
        for (size_t i=existing.size();i<ws.size();++i) {
            const auto& item=ws[i];
            if (item.r.layer==31 && (item.net=="VDD" || item.net=="VSS") &&
                (item.r.bottom==0 || item.r.top==h))
                layout.boundary_straps.push_back(layout.boxes.size());
            layout.boxes.push_back(item.r);
        }
        layout.labels=std::move(retained);
        return true;
    }
    return false;
}
}
