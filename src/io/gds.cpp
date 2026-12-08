#include "core.hpp"
#include "tech/tsmc7/multirow.hpp"
#include "tech/tsmc7/layout.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace stdgen {
namespace {

// GDSII is big endian. ASAP7 uses nm coordinates; N7 uses half-nanometres.
class Gds {
    using Bytes = std::vector<std::uint8_t>;
    std::ofstream out;
    int dbu_per_coordinate;

    static void word(Bytes& bytes, unsigned value) {
        bytes.push_back(static_cast<std::uint8_t>(value >> 8));
        bytes.push_back(static_cast<std::uint8_t>(value));
    }
    static void dword(Bytes& bytes, std::uint32_t value) {
        word(bytes, value >> 16);
        word(bytes, value);
    }
    void record(int type, int format, Bytes data = {}) {
        if (data.size() % 2) data.push_back(0);
        if (data.size() + 4 > std::numeric_limits<std::uint16_t>::max())
            throw std::runtime_error("GDS record exceeds size limit");
        Bytes header;
        word(header, data.size() + 4);
        header.push_back(type);
        header.push_back(format);
        out.write(reinterpret_cast<const char*>(header.data()), header.size());
        if (!data.empty())
            out.write(reinterpret_cast<const char*>(data.data()), data.size());
    }
    void integer(int type, unsigned value, int format = 2) {
        Bytes data;
        word(data, value);
        record(type, format, data);
    }
    void ascii(int type, const std::string& str) {
        record(type, 6, Bytes(str.begin(), str.end()));
    }
    void xy(std::initializer_list<std::pair<int,int>> vertices) {
        Bytes data;
        for (const auto& [x,y] : vertices) {
            for (int coord : {x,y}) {
                std::int64_t dbu = std::int64_t(coord) * dbu_per_coordinate;
                if (dbu < INT32_MIN || dbu > INT32_MAX)
                    throw std::runtime_error("GDS coordinate outside signed 32-bit range");
                dword(data, static_cast<std::uint32_t>(dbu));
            }
        }
        record(0x10, 3, data);
    }
public:
    Gds(const std::filesystem::path& file, const std::string& cell, bool n7_grid = false) : dbu_per_coordinate(n7_grid ? 1 : 4) {
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(file, std::ios::binary);
        std::time_t now = std::time(nullptr);
        auto time = *std::localtime(&now);
        Bytes dates;
        for (int i = 0; i < 2; ++i)
            for (int field : {time.tm_year + 1900, time.tm_mon + 1, time.tm_mday,
                              time.tm_hour, time.tm_min, time.tm_sec}) word(dates, field);
        integer(0x00, 600);
        record(0x01, 2, dates);
        ascii(0x02, cell);
        // Both profiles use micrometres as user units. The N7 decks require 2000 DBU/um.
        if (n7_grid) record(0x03, 5, {0x3e,0x20,0xc4,0x9b,0xa5,0xe3,0x53,0xf8,
                                     0x39,0x22,0x5c,0x17,0xd0,0x4d,0xad,0x2a});
        else record(0x03, 5, {0x3e,0x10,0x62,0x4d,0xd2,0xf1,0xa9,0xfc,
                          0x39,0x11,0x2e,0x0b,0xe8,0x26,0xd6,0x95});
        record(0x05, 2, dates);
        ascii(0x06, cell);
    }
    void box(int layer, int datatype, int x1, int y1, int x2, int y2) {
        if (x2 < x1) std::swap(x1, x2);
        if (y2 < y1) std::swap(y1, y2);
        record(0x08, 0);
        integer(0x0d, layer);
        integer(0x0e, datatype);
        xy({{x1,y1},{x1,y2},{x2,y2},{x2,y1},{x1,y1}});
        record(0x11, 0);
    }
    void text(int layer, const std::string& label, int x, int y, int texttype = 251) {
        record(0x0c, 0);
        integer(0x0d, layer);
        integer(0x16, texttype);
        integer(0x17, 4, 1);
        record(0x0f, 3, {0,0,0,1});
        integer(0x1a, 0, 1);
        xy({{x,y}});
        ascii(0x19, label);
        record(0x11, 0);
    }
    void finish() {
        record(0x07, 0);
        record(0x04, 0);
        out.close();
    }
};

void devices(Gds& gds, const std::vector<Placed>& devices, const Config& c) {
    for (const auto& t : devices) {
        const bool p_top = (c.nppn == 1) != (t.row % 2 != 0);
        const bool top = t.fet.pmos == p_top;
        const int origin = 216 * t.row;
        const int rail = origin + (top ? 216 : 0);
        const int fin_base = origin + (top ? 189 : 27);
        const int fin_end = fin_base + (top ? -1 : 1) * 27 * t.fet.fins;
        const int base = t.x * (c.cpp / 2) - c.cpp / 2;
        gds.box(11, 0, base + 19, fin_base, base + 89, fin_end);
        for (int side : {0, 1}) {
            const int x = base + c.cpp * side;
            gds.box(18, 0, x + 18, rail - 9, x + 36, rail + 9);
            gds.box(88, 0, x + c.lg / 2 + c.lext, fin_base,
                    x + c.cpp - c.lg / 2 - c.lext, fin_end);
            const auto& net = (side == 0) == t.flipped ? t.fet.source : t.fet.drain;
            if (net == "VDD" || net == "VSS")
                gds.box(17, 0, x + 15, rail, x + 39, fin_end);
        }
    }
}

void base_layout(Gds& gds, Gds* debug, const Placement& placement, const Config& c) {
    const int left = -c.cpp;
    const int half_pitch = c.cpp / 2;
    const int right = placement.width * half_pitch + c.cpp;
    const int height = c.rows * 216;
    const int extension = (c.tfin - 7) / 2;
    for (int i = 0; i < 8 * c.rows; ++i)
        gds.box(2, 0, left, 10 + 27*i - extension, right, 17 + 27*i + extension);
    gds.box(100, 0, left, -9, right, height - 9);
    gds.box(c.vt, 0, left, -9, right, height - 9);

    std::vector<std::set<int>> occupied(c.rows);
    for (const auto* type : {&placement.n,&placement.p})
        for (const auto& t : *type)
            occupied.at(t.row).insert(t.x);

    // Rails are shared between adjacent row pairs. StdGen labels each side
    // separately, so the two coincident supply texts at a shared rail are retained.
    for (int y = 0; y <= height; y += 216) {
        gds.box(19, 0, left, y-9, right, y+9);
        gds.box(16, 0, left, y-8, right, y+8);
        gds.box(10, 0, left, y-22, right, y+22);
    }
    for (int row = 0; row < c.rows; ++row) {
        const int y = 216*row;
        const bool p_top = (c.nppn == 1) != (row % 2 != 0);
        const int n_base = y + (p_top ? 0 : 108);
        const int p_base = y + (p_top ? 108 : 0);
        gds.box(12, 0, left, n_base, right, n_base + 108);
        for (int layer : {1, 13}) gds.box(layer, 0, left, p_base, right, p_base + 108);
        gds.text(1, "VDD", left + 20, y + (p_top ? 150 : 66));
        gds.text(3, "VSS", left - 120, y + (p_top ? 66 : 150));
        gds.text(19, p_top ? "VSS" : "VDD", left, y);
        gds.text(19, p_top ? "VDD" : "VSS", left, y+216);

        gds.box(10, 0, left, y+84, 0, y+132);
        gds.box(10, 0, right - c.cpp, y+84, right, y+132);
        for (int i = 0; i < placement.width / 2 + 2; ++i) {
            // The writer advances by full CPP, even when CPP/2 rounds down.
            const int x = -half_pitch - c.lg/2 + i*c.cpp;
            gds.box(7, 0, x, y, x + c.lg, y+216);
            if (debug) debug->box(7, 0, -37 + i*54, y, -17 + i*54, y+216);
        }
        for (int x = 0; x < placement.width; x += 2)
            if (!occupied[row].count(x))
                gds.box(10, 0, x*half_pitch, y+84, (x+2)*half_pitch, y+132);
    }
    devices(gds, placement.n, c);
    devices(gds, placement.p, c);
}

struct GridBox {
    int z, x1, y1, x2, y2;
    auto key() const { return std::tie(z, x1, y1, x2, y2); }
    bool operator<(const GridBox& rhs) const { return key() < rhs.key(); }
};

int grid_column(const Point& point, int half_pitch) {
    if (point.col >= 0) return point.col;
    if (half_pitch == 0) throw std::runtime_error("route point missing logical column at zero pitch");
    return point.x / half_pitch;
}

// SimpleRouter::storePath coalesces collinear steps along each A* parent
// chain separately. RouterResult::addSegment expands a layer change across
// every metal and via level in the stack. A via on another branch therefore
// does not split a straight segment that already crosses its position.
std::vector<GridBox> branch_boxes(const NetRoute& net, int half_pitch) {
    std::vector<GridBox> boxes;
    auto emit = [&](Point a, Point b) {
        int x = grid_column(a,half_pitch), u = grid_column(b,half_pitch);
        if (x == u && a.y == b.y) {
            if (a.z == 0 && b.z == 0) return; // a trivial contact-only path
            for (int z=std::min(a.z,b.z); z<=std::max(a.z,b.z); ++z)
                boxes.push_back({z,x,a.y,x,a.y});
        } else {
            if (a.z != b.z || (x != u && a.y != b.y))
                throw std::runtime_error("non-Manhattan route branch");
            boxes.push_back({a.z,std::min(x,u),std::min(a.y,b.y),std::max(x,u),std::max(a.y,b.y)});
        }
    };
    auto direction = [&](Point a, Point b) {
        return std::array<int,3>{grid_column(b,half_pitch)-grid_column(a,half_pitch), b.y-a.y,b.z-a.z};
    };
    for (const auto& path : net.paths) {
        if (path.empty()) continue;
        std::size_t start = 0;
        for (std::size_t i=1; i+1<path.size(); ++i) {
            if (direction(path[i-1],path[i]) != direction(path[i],path[i+1])) {
                emit(path[start],path[i]);
                start = i;
            }
        }
        emit(path[start],path.back());
    }
    return boxes;
}

// Edge-only callers lack the original branch boundaries. Keep their geometric
// reconstruction, splitting merged lines at intermediate contact and via pads.
std::vector<GridBox> route_boxes(const NetRoute& net, int half_pitch) {
    if (!net.paths.empty()) return branch_boxes(net,half_pitch);
    std::set<GridBox> boxes;
    using Line = std::tuple<int,bool,int>;  // layer, horizontal, fixed coordinate
    std::map<Line,std::vector<std::pair<int,int>>> runs;
    auto pad = [&](Point p, int col) { boxes.insert({p.z,col,p.y,col,p.y}); };
    for (const auto& [a,b] : net.edges) {
        const int ca = grid_column(a,half_pitch), cb = grid_column(b,half_pitch);
        if (a.z != b.z) {
            if (ca != cb || a.y != b.y || std::abs(a.z-b.z) != 1)
                throw std::runtime_error("invalid interlayer routing edge");
            pad(a,ca);
            pad(b,cb);
        } else {
            if (ca != cb && a.y != b.y) throw std::runtime_error("non-Manhattan wire");
            if (ca == cb && a.y == b.y) { pad(a,ca); continue; }
            const bool horizontal = a.y == b.y;
            int lo = horizontal ? ca : a.y, hi = horizontal ? cb : b.y;
            if (hi < lo) std::swap(lo,hi);
            runs[{a.z,horizontal,horizontal ? a.y : ca}].push_back({lo,hi});
        }
    }
    std::map<Line,std::set<int>> pads;
    for (const auto& p : boxes) {
        pads[{p.z,true,p.y1}].insert(p.x1);
        pads[{p.z,false,p.x1}].insert(p.y1);
    }
    for (auto& [line, intervals] : runs) {
        const auto& [z,horizontal,fixed] = line;
        auto segment = [&](int lo, int hi) {
            if (horizontal) boxes.insert({z,lo,fixed,hi,fixed});
            else boxes.insert({z,fixed,lo,fixed,hi});
        };
        const auto& stops = pads[line];
        auto emit = [&](int lo, int hi) {
            for (auto i = stops.upper_bound(lo); i != stops.end() && *i < hi; ++i) {
                segment(lo,*i);
                lo = *i;
            }
            segment(lo,hi);
        };
        std::sort(intervals.begin(),intervals.end());
        auto [lo,hi] = intervals.front();
        for (std::size_t i = 1; i < intervals.size(); ++i) {
            auto [start,end] = intervals[i];
            if (start > hi) { emit(lo,hi); lo = start; hi = end; }
            else hi = std::max(hi,end);
        }
        emit(lo,hi);
    }
    return {boxes.begin(),boxes.end()};
}

void wires(Gds& gds, Gds* debug, const NetRoute& net, int net_id, int half_pitch,
           bool external_pin) {
    constexpr std::array<int,6> layer = {18,19,21,20,25,30};
    constexpr std::array<int,6> hx = {9,14,9,14,9,14};
    constexpr std::array<int,6> hy = {9,9,9,14,9,9};
    for (auto b : route_boxes(net,half_pitch)) {
        if (b.z < 0 || b.z > 5) throw std::runtime_error("unknown routing layer");
        const int x1 = b.x1 * half_pitch, x2 = b.x2 * half_pitch;
        gds.box(layer[b.z], 0, x1-hx[b.z], b.y1-hy[b.z], x2+hx[b.z], b.y2+hy[b.z]);
        // See main at 0x417b80 and 0x417cca for the alternating contact enclosures.
        if (b.z == 0)
            gds.box(b.x1 % 2 == 0 ? 17 : 16, 0, x1-12,b.y1-10,x2+12,b.y2+10);
        if (debug) {
            debug->box(b.z, net_id, b.x1*27-9, b.y1-9, b.x2*27+9, b.y2+9);
            if (b.z == 0) debug->text(0, net.name, b.x2*27, b.y2);
        }
    }
    if (external_pin && net.pin.z == 5) gds.text(30, net.name, net.pin.x, net.pin.y);
}

// Stage both streams on the destination filesystem. Only finalized streams enter the
// publish step. Concurrent writers using this implementation serialize that step.
class StagingDirectory {
public:
    std::filesystem::path path;
    bool keep = false;
    explicit StagingDirectory(const std::filesystem::path& parent) {
        std::string pattern = (parent / ".stdgen-XXXXXX").string();
        if (!::mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "create GDS staging directory");
        path = pattern;
    }
    ~StagingDirectory() {
        std::error_code error;
        if (!keep) std::filesystem::remove_all(path, error);
    }
};

class PublishLock {
    int fd;
public:
    explicit PublishLock(const std::filesystem::path& parent) {
        fd = ::open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        if (fd < 0) throw std::system_error(errno, std::generic_category(), "open GDS directory");
        while (::flock(fd, LOCK_EX) < 0) {
            if (errno == EINTR) continue;
            int error = errno;
            ::close(fd);
            throw std::system_error(error, std::generic_category(), "lock GDS directory");
        }
    }
    ~PublishLock() { ::close(fd); }
};

bool replaceable(const std::filesystem::path& destination) {
    auto status = std::filesystem::symlink_status(destination);
    if (!std::filesystem::exists(status)) return false;
    if (!std::filesystem::is_regular_file(status))
        throw std::runtime_error("GDS destination is not a regular file: " + destination.string());
    return true;
}
}  // namespace

void validate_n7(const Cell& c) {
    if (c.filtered_devices || c.devices.empty())
        throw std::runtime_error("H240 expects active devices without discarded dummy transistors");
    std::set<std::string> signals;
    for (const auto& f:c.devices) {
        const auto supply=f.pmos ? "VDD" : "VSS";
        if (f.fins!=2 || f.other_parameters || (f.length!="8n" && f.length!="8e-09" && f.length!="8e-9")
            || f.model!=(f.pmos ? "pch_svt_mac" : "nch_svt_mac") || f.bulk!=(f.pmos ? "VPP" : "VBB"))
            throw std::runtime_error("H240 requires L=8n, two-fin SVT fingers with separate body ports");
        for (auto pin:{&f.gate,&f.drain,&f.source}) {
            const auto& net=*pin;
            const bool legal_rail=pin==&f.gate ? n7::own_rail_diffusions(f) : net==supply;
            if (net=="VPP" || net=="VBB" || (n7::rail(net) && !legal_rail))
                throw std::runtime_error("H240 unsupported supply or body access on " + f.name);
            signals.insert(net);
        }
    }
    const std::set<std::string> pins(c.pins.begin(),c.pins.end());
    for (const auto* power:{"VDD","VSS","VPP","VBB"})
        if (!pins.count(power)) throw std::runtime_error("missing H240 power/body pin");
    for (const auto& pin:c.pins)
        if (pin!="VBB" && pin!="VPP" && !signals.count(pin)) throw std::runtime_error("unconnected pin "+pin);
}

void write_n7(const std::filesystem::path& path, const Cell& cell, const Placement& placement,
              const std::vector<NetRoute>& routes) {
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    StagingDirectory stage(parent);
    const auto staged = stage.path / "layout";
    Gds layout(staged, cell.name, true); // drawing grid and stream DBU are both 0.5 nm
    n7::draw(layout, placement, routes);
    layout.finish();
    PublishLock lock(parent);
    replaceable(path);
    std::filesystem::rename(staged, path);
}

void n7::write_rows(const std::filesystem::path& path,const Cell& cell,const RowGeometry& geometry) {
    const auto parent=path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    StagingDirectory stage(parent);
    Gds out(stage.path/"layout",cell.name,true);
    for (const auto& b:geometry.boxes) out.box(b.layer,b.mask,b.left,b.bottom,b.right,b.top);
    for (const auto& l:geometry.labels) out.text(l.layer,l.name,l.x,l.y,l.type);
    out.finish();
    PublishLock lock(parent);
    replaceable(path);
    std::filesystem::rename(stage.path/"layout",path);
}

void write_gds(const std::filesystem::path& path, const Cell& cell, const Placement& placement,
               const Config& config, const std::vector<NetRoute>& routes, bool debug_requested) {
    const auto debug_path = path.parent_path() / (path.stem().string() + "_routing.gds2");
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    StagingDirectory stage(parent);
    const auto staged_layout = stage.path / "layout", staged_debug = stage.path / "routing";
    Gds layout(staged_layout,cell.name);
    std::optional<Gds> debug;
    if (debug_requested) debug.emplace(staged_debug,cell.name);
    Gds* debug_stream = debug ? &*debug : nullptr;
    base_layout(layout,debug_stream,placement,config);
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const auto& net = routes[i];
        const bool external = std::find(cell.pins.begin(),cell.pins.end(),net.name) != cell.pins.end();
        wires(layout,debug_stream,net,static_cast<int>(i),config.cpp/2,external);
    }
    layout.finish();
    if (debug) debug->finish();
    PublishLock lock(parent);
    replaceable(path);
    if (!debug) {
        std::filesystem::rename(staged_layout, path);
        return;
    }
    const auto backup = stage.path / "previous-routing";
    const bool had_debug = replaceable(debug_path);
    if (had_debug) std::filesystem::copy_file(debug_path, backup);
    std::filesystem::rename(staged_debug, debug_path);
    try {
        std::filesystem::rename(staged_layout, path);
    } catch (...) {
        std::error_code recovery;
        if (had_debug) std::filesystem::rename(backup, debug_path, recovery);
        else std::filesystem::remove(debug_path, recovery);
        if (recovery) {
            stage.keep = true;
            throw std::runtime_error("failed to restore GDS output pair; staging directory: " +
                                     stage.path.string());
        }
        throw;
    }
}
}  // namespace stdgen
