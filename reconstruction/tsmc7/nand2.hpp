#pragma once
#include "../core.hpp"
#include <set>
#include <stdexcept>

namespace stdgen::n7 {
struct NandPins { std::string lower_gate, upper_gate, output; };

// Orient the series chain from VSS; each gate also drives a parallel pull-up.
inline NandPins nand2_pins(const Cell& c) {
    auto reject = [] { throw std::runtime_error("N7 template needs a seven-pin, L=8n, two-fin SVT NAND2 with separate VPP/VBB"); };
    if (c.filtered_devices || c.devices.size()!=4 || c.pins.size()!=7) reject();
    const Fet *foot=nullptr, *head=nullptr;
    std::vector<const Fet*> pullups;
    for (const auto& f : c.devices) {
        if (f.fins!=2 || f.other_parameters || (f.length!="8n" && f.length!="8e-09" && f.length!="8e-9")) reject();
        if (f.pmos && f.model=="pch_svt_mac" && f.bulk=="VPP") pullups.push_back(&f);
        else if (!f.pmos && f.model=="nch_svt_mac" && f.bulk=="VBB") {
            auto& slot=(f.source=="VSS" || f.drain=="VSS") ? foot : head;
            if (slot) reject();
            slot=&f;
        } else reject();
    }
    if (!foot || !head || pullups.size()!=2) reject();
    auto opposite = [&](const Fet& f,const std::string& net) {
        if ((f.source==net)==(f.drain==net)) reject();
        return f.source==net ? f.drain : f.source;
    };
    const auto mid=opposite(*foot,"VSS"), output=opposite(*head,mid);
    std::set<std::string> gates;
    for (const auto* p : pullups) {
        if (opposite(*p,"VDD")!=output) reject();
        gates.insert(p->gate);
    }
    std::set<std::string> pins{foot->gate,head->gate,output,"VDD","VSS","VPP","VBB"};
    if (gates!=std::set<std::string>{foot->gate,head->gate} || pins.size()!=7 ||
        pins.count(mid) || pins!=std::set<std::string>(c.pins.begin(),c.pins.end())) reject();
    return {foot->gate,head->gate,output};
}

// H240 / P57 D1. Coordinates below are half-nanometres. Place two signal
// gates between boundary PODEs, three diffusion contacts and two M0 masks.
template<class Writer>
void draw_nand2(Writer& g, const NandPins& pins) {
    constexpr int pitch=114, h=480, w=4*pitch;
    auto box=[&](int layer,int type,int x1,int y1,int x2,int y2){g.box(layer,type,x1,y1,x2,y2);};
    box(108,0,0,0,w,h);    // prBoundary
    box(250,28,0,0,w,h);   // FB9 fin boundary
    box(17,17,0,0,w,h);    // TPO
    box(3,0,0,h/2,w,h);    // NW
    for (int layer : {23,26}) box(layer,0,0,0,w,h/2); // VTS_N, NP
    for (int layer : {24,25}) box(layer,0,0,h/2,w,h); // VTS_P, PP
    for (int y : {64,340}) {
        box(6,0,49,y,w-49,y+76); // two-fin OD
        for (int x : {pitch/2,w-pitch/2}) box(206,28,x-8,y,x+8,y+76);
    }
    for (int x=pitch/2;x<w;x+=pitch) box(17,0,x-8,0,x+8,h); // includes both PODE gates
    for (int y : {0,h}) {
        box(17,11,0,y-16,w,y+16); // CPO
        box(98,1,0,y-60,w,y+60);  // CCP
    }
    for (int x=pitch;x<w;x+=pitch) box(84,0,x-24,0,x+24,h); // MD
    for (int x : {0,w}) box(84,160,x-57,144,x+57,336); // boundary CMD
    box(84,20,57,144,w-57,336);
    for (int y : {-10,420}) box(84,20,-57,y,57,y+70);
    box(84,20,171,-10,w+57,60);
    box(84,20,171,420,285,490);
    box(84,20,w-57,420,w+57,490);
    for (int x : {pitch+pitch/2,2*pitch+pitch/2}) {
        box(84,2,x-20,180,x+20,220);    // MP to the signal gates
        box(179,270,x-16,184,x+16,216); // VG
    }
    for (int i=0;i<6;++i) {
        int y=(i==5 ? h : i*80+40);
        if (i==0) y=0;
        int half=(i==0 || i==5) ? 60 : 20;
        box(180,i%2 ? 256 : 255,0,y-half,w,y+half); // M0 tracks
    }
    for (int x : {0,w}) {
        for (int type : {109,165}) box(180,type,x-24,120,x+24,440);
        for (int type : {110,166}) box(180,type,x-24,40,x+24,360);
    }
    box(180,109,2*pitch-24,120,2*pitch+24,280); // separate input nets on middle track
    for (int x : {pitch,3*pitch}) {
        box(179,270,x-20,426,x+20,466);
        box(179,274,x-20,426,x+20,534);
    }
    box(179,270,pitch-20,14,pitch+20,54);
    box(179,274,pitch-20,-54,pitch+20,54);
    box(179,250,2*pitch-20,340,2*pitch+20,380); // pull-up output VD
    box(179,250,3*pitch-16,104,3*pitch+16,136); // pull-down output VD
    for (int x : {pitch,3*pitch}) {
        box(159,250,x-20,180,x+20,220);
        // Center the 120-nm input landing between the row edges. This keeps
        // end-to-end spacing when the adjacent row is reflected across X.
        box(31,256,x-37,120,x+37,360);
    }
    for (int y : {120,360}) box(159,250,2*pitch-20,y-20,2*pitch+20,y+20);
    box(31,255,2*pitch-37,40,2*pitch+37,440);
    g.text(202,pins.lower_gate,pitch,180,31);
    g.text(202,pins.upper_gate,3*pitch,180,31);
    g.text(202,pins.output,2*pitch,240,31);
    g.text(202,"VSS",pitch/2,0,180);
    g.text(202,"VDD",pitch/2,h,180);
    g.text(202,"VBB",pitch+pitch/2,0,2);
    g.text(202,"VPP",pitch+pitch/2,h,3);
}
}
