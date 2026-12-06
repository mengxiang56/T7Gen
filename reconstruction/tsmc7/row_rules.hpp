#pragma once

namespace stdgen::n7 {
// All horizontal distances are in half nanometres.
constexpr int cm0_mask_pitch = 228, cm0_long_b_pitch = 171;
inline bool cm0_pair_ok(int dx,bool both_long_b) {
    return dx>=cm0_mask_pitch || (both_long_b && dx==cm0_long_b_pitch);
}

// CMD contour state bits: lower MD, upper MD, or both (a preplanned bridge).
inline int md_step_errors(int old,int next,bool mature) {
    if (old==next) return 0;
    return int(!mature && old!=3 && !(next==3 && old!=0))+
           int((old^next)==3 && old!=3 && next!=3);
}
}
