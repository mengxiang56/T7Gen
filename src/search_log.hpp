#pragma once

#include <iostream>
#include <mutex>
#include <sstream>

namespace stdgen {
// Format off-lock so placement and router workers share only the final write.
inline void write_search_line(const std::string& line) {
    static std::mutex log_mu;
    std::lock_guard lock(log_mu);
    std::cout<<line<<std::flush;
}
template<class... Args>
void search_log(const Args&... parts) {
    std::ostringstream line;
    (line<<...<<parts);
    line<<'\n';
    write_search_line(line.str());
}
}
