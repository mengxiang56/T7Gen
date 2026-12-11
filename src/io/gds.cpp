#include "core.hpp"
#include "tech/tsmc7/multirow.hpp"
#include "tech/tsmc7/layout.hpp"
#include "tech/tsmc7/single_row_geometry.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace stdgen {
namespace {

// GDSII records are big-endian. H240 coordinates and stream DBU are both 0.5 nm.
class Gds {
    using Bytes = std::vector<std::uint8_t>;
    std::ofstream out;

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
            dword(data, static_cast<std::uint32_t>(x));
            dword(data, static_cast<std::uint32_t>(y));
        }
        record(0x10, 3, data);
    }
public:
    Gds(const std::filesystem::path& file, const std::string& cell) {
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
        record(0x03, 5, {0x3e,0x20,0xc4,0x9b,0xa5,0xe3,0x53,0xf8,
                         0x39,0x22,0x5c,0x17,0xd0,0x4d,0xad,0x2a});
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

// Finalize the layout on the destination filesystem before publishing it.
class StagingDirectory {
public:
    std::filesystem::path path;
    explicit StagingDirectory(const std::filesystem::path& parent) {
        std::string pattern = (parent / ".stdgen-XXXXXX").string();
        if (!::mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "create GDS staging directory");
        path = pattern;
    }
    ~StagingDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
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

void check_destination(const std::filesystem::path& destination) {
    auto status = std::filesystem::symlink_status(destination);
    if (!std::filesystem::exists(status)) return;
    if (!std::filesystem::is_regular_file(status))
        throw std::runtime_error("GDS destination is not a regular file: " + destination.string());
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
    n7::RowGeometry geometry;
    std::vector<const NetRoute*> owners;
    for (const auto& net:routes) owners.push_back(&net);
    auto cuts=n7::native_cuts(owners,n7::width(placement),nullptr,&placement.pin_landing);
    if (cuts.violations) throw std::runtime_error("infeasible VIA0/CM0 assignment");
    n7::draw(geometry,placement,routes,&cuts);
    geometry=n7::shape_pin_stems(geometry,n7::width(placement),1);
    if (!n7::native_metal_edges_ok(geometry,n7::width(placement),1))
        throw std::runtime_error("single-row VIA0/metal verification failed");
    std::string failure;
    if (!n7::printed_single_devices_ok(geometry,placement,routes,failure)) throw std::runtime_error(failure);
    n7::write_rows(path,cell,geometry);
}

void n7::write_rows(const std::filesystem::path& path,const Cell& cell,const RowGeometry& geometry) {
    const auto parent=path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    StagingDirectory stage(parent);
    Gds out(stage.path/"layout",cell.name);
    for (const auto& b:geometry.boxes) out.box(b.layer,b.mask,b.left,b.bottom,b.right,b.top);
    for (const auto& l:geometry.labels) out.text(l.layer,l.name,l.x,l.y,l.type);
    out.finish();
    PublishLock lock(parent);
    check_destination(path);
    std::filesystem::rename(stage.path/"layout",path);
}

}  // namespace stdgen
