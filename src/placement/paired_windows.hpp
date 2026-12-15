#pragma once
#include "core.hpp"
#include <string_view>
namespace stdgen::placement::paired {
using Ends = std::array<std::string_view,2>;

// Each column keeps its original gate pair. Only the two cut ends change
// when a run of columns moves, even if it is inserted in reverse order.
struct Site {
    std::array<const Placed*,2> device;
    Ends left, right;
    bool reversed = false;
    int x() const { return device[0]->x/2; }
    int row() const { return device[0]->row; }
    void reverse() {
        std::swap(left,right);
        reversed = !reversed;
    }
};
using Row = std::vector<Site>;

std::vector<Row> extract(const Placement&,int count,int width);
std::optional<Placement> pack(const Placement&,const std::vector<Row>&,int width);
}
