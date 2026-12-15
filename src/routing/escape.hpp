#pragma once
#include "tech/tsmc7/access.hpp"
#include <cstdlib>
#include <cstdint>
#include <string_view>

namespace stdgen::routing_detail {
// Keep explicit legacy modes for equivalence tests. The production
// router uses exit-aware ordering and the original seeds together.
enum class EscapeMode { Original, Fast, Explore };
inline EscapeMode escape_mode() {
    const char* value=std::getenv("STDGEN_ESCAPE_ROUTING");
    if (value && std::string_view(value)=="0") return EscapeMode::Original;
    if (value && std::string_view(value)=="fast") return EscapeMode::Fast;
    return EscapeMode::Explore;
}

// A trial landing needs only zero-conflict reachability. Use the same
// contour and age states as contact_window(), without constructing a list
// of terminals, scoring suboptimal paths or tracing a contour backwards.
inline bool reachable_contact_window(const std::vector<std::vector<int>>& sites,
                                     int last,int bridge,int col,int track) {
    if (bridge==0 || bridge==last) return false;
    using Mask=std::uint8_t;
    static const auto transitions=[] {
        std::array<std::array<Mask,256>,16> table{};
        for (int allowed=1;allowed<16;++allowed)
            for (int old=0;old<8;++old) for (int s=0;s<4;++s)
                if ((allowed&(1<<s)) && !n7::md_step_errors(old/2,s,old%2)) {
                    int next=2*s+int(old/2==s || old/2==3);
                    for (int prior=1;prior<256;++prior)
                        if (prior&(1<<old)) table[allowed][prior]|=1<<next;
                }
        return table;
    }();
    std::vector<Mask> allowed(last/2+1,7);
    if (bridge>=0 && bridge<=last && bridge%2==0) allowed[bridge/2]=8;
    auto add=[&](int c,int t) {
        if (t!=4 && t!=6) return;
        const Mask required=t==4 ? 0b1010 : 0b1100;
        if (c%2==0) allowed[c/2]&=required;
        else {
            allowed[c/2]&=~required;
            allowed[c/2+1]&=~required;
        }
    };
    for (int c=0;c<=last;++c) for (int t:sites[c]) add(c,t);
    add(col,track);
    auto solve=[&](int left) {
        Mask reachable=0;
        for (int i=0;i<=last/2;++i) {
            Mask valid=allowed[i];
            if (bridge>=0 && 2*i==bridge-2) valid&=1<<left;
            if (bridge>=0 && 2*i==bridge+2) valid&=1<<(3-left);
            if (!i) {
                for (int s=0;s<4;++s) if (valid&(1<<s)) reachable|=1<<(2*s+int(s!=0));
            } else reachable=transitions[valid][reachable];
            if (!reachable) return false;
        }
        return last==0 || (reachable&~1)!=0;
    };
    return solve(1) || (bridge>=0 && solve(2));
}
} // namespace stdgen::routing_detail
