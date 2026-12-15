#pragma once
#include "core.hpp"
#include "nlohmann/json.hpp"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>

namespace stdgen::n7 {
// Optional journal for automatic native row searches. A completed, disconnected
// population attempt can be skipped. Connected candidates always run live gates.
class SearchCheckpoint {
    using Json=nlohmann::json;
    using Path=std::filesystem::path;
    Path root;
    int lock_fd=-1;
    static std::string contents(const Path& p) {
        std::ifstream f(p,std::ios::binary);
        if (!f) throw std::runtime_error("cannot read checkpoint input "+p.string());
        return {std::istreambuf_iterator<char>(f),{}};
    }
    static void publish(const Path& file,const std::string& data) {
        const auto temp=file.string()+".tmp";
        std::ofstream f;
        f.exceptions(std::ios::failbit|std::ios::badbit);
        f.open(temp,std::ios::binary); f<<data; f.close();
        std::filesystem::rename(temp,file);
    }
    void bind(const Path& path,const std::string& data) {
        if (!std::filesystem::exists(path)) publish(path,data);
        else if (contents(path)!=data)
            throw std::runtime_error("incompatible checkpoint input "+path.string());
    }
    static Json point(Point p) {return {p.x,p.y,p.z,p.col};}
    static Point point(const Json& p) {return {p.at(0),p.at(1),p.at(2),p.at(3)};}
public:
    SearchCheckpoint(const Cell& cell,const Config& cfg) {
        const auto* dir=std::getenv("STDGEN_SEARCH_CHECKPOINT");
        if (!dir || !*dir) return;
        if (cfg.negotiated_routing || !cfg.fixed_devices.empty())
            throw std::runtime_error("search checkpoint requires automatic population placement");
        root=Path(dir)/cell.name;
        std::filesystem::create_directories(root);
        lock_fd=open((root/"lock").c_str(),O_CREAT|O_RDWR,0600);
        if (lock_fd<0 || flock(lock_fd,LOCK_EX|LOCK_NB)!=0)
            throw std::runtime_error("search checkpoint in use or inaccessible");
        auto binary=std::filesystem::read_symlink("/proc/self/exe");
        bind(root/"generator",contents(binary));
        bind(root/"netlist.cdl",contents(cfg.cdl));
        if (cfg.sat_fallback)
            for (auto& e:std::filesystem::directory_iterator(binary.parent_path()/"h240_sat"))
                if (e.path().extension()==".py") bind(root/e.path().filename(),contents(e.path()));
        bind(root/"settings.json",Json({{"version",1},{"rows",cfg.rows},{"cap",cfg.max_metal_layer},
            {"width",cfg.fixed_width_nm},{"static_m0",cfg.static_m0_protection},
            {"library",cfg.library_neighbors},{"sat",cfg.sat_fallback}}).dump());
    }
    ~SearchCheckpoint() {if (lock_fd>=0) close(lock_fd);}
    Path layout(const Placement& p) {
        if (root.empty()) return {};
        std::ostringstream d;
        for (auto band:{&p.n,&p.p}) for (auto& a:*band) {
            auto& f=a.fet;
            d<<f.name<<' '<<a.row<<' '<<a.x<<' '<<(a.flipped?f.source:f.drain)
             <<' '<<f.gate<<' '<<(a.flipped?f.drain:f.source)<<'\n';
        }
        // Keep the physical identity and width separate from the contact mode.
        auto bytes=d.str();
        std::ostringstream id;
        id<<p.width<<'-'<<std::hex<<std::hash<std::string>{}(bytes);
        auto dir=root/id.str();
        std::filesystem::create_directories(dir);
        bind(dir/"devices.tsv",bytes); // also detects hash collisions
        return dir;
    }
    static std::string mode(const Placement& p) {
        return std::string(p.extend_pode?"extended":"standard")+(p.plan_contacts?"-planned":"-plain")+(p.signal_bridge_row>=0?"-local-md-"+std::to_string(p.signal_bridge_row):"");
    }
    static Path attempt(const Path& dir,const Placement& p,unsigned seed) {
        return dir.empty()?Path{}:dir/(mode(p)+"-"+std::to_string(seed)+".json");
    }
    static bool restore(const Path& file,std::vector<NetRoute>& nets,bool& exhausted) {
        if (file.empty() || !std::filesystem::exists(file)) return false;
        auto rec=Json::parse(contents(file));
        if (!rec.at("exhausted").get<bool>() || rec.at("disconnected").get<int>()<=0) return false;
        nets=decode_routes(rec.at("nets"));
        const auto missing=std::count_if(nets.begin(),nets.end(),[](const auto& net){return !net.connected;});
        if (!missing || missing!=rec.at("disconnected").get<int>())
            throw std::runtime_error("inconsistent checkpoint connectivity "+file.string());
        exhausted=true;
        return true;
    }
    static std::vector<NetRoute> decode_routes(const Json& records) {
        if (!records.is_array()) throw std::runtime_error("expected route array");
        std::vector<NetRoute> nets;
        for (const auto& n:records) {
            NetRoute net{n.at("name"),{},{},point(n.at("pin")),n.at("connected")};
            for (const auto& pt:n.at("terminals")) net.terminals.push_back(point(pt));
            for (const auto& edge:n.at("edges")) net.edges.emplace_back(point(edge.at(0)),point(edge.at(1)));
            for (const auto& path:n.at("paths")) {
                net.paths.emplace_back();
                for (const auto& pt:path) net.paths.back().push_back(point(pt));
            }
            nets.push_back(std::move(net));
        }
        return nets;
    }
    static Json encode_routes(const std::vector<NetRoute>& nets) {
        auto records=Json::array();
        for (auto& net:nets) {
            Json n={{"name",net.name},{"connected",net.connected},{"pin",point(net.pin)},
                    {"terminals",Json::array()},{"edges",Json::array()},{"paths",Json::array()}};
            for (auto pt:net.terminals) n["terminals"].push_back(point(pt));
            for (auto [a,b]:net.edges) n["edges"].push_back({point(a),point(b)});
            for (auto& branch:net.paths) {
                auto path=Json::array();
                for (auto pt:branch) path.push_back(point(pt));
                n["paths"].push_back(std::move(path));
            }
            records.push_back(std::move(n));
        }
        return records;
    }
    static void save(const Path& file,unsigned trial,unsigned variant,int width_nm,
                     const std::vector<NetRoute>& nets,bool exhausted) {
        if (file.empty()) return;
        Json rec={{"trial",trial},{"variant",variant},{"width_nm",width_nm},{"exhausted",exhausted},
                  {"nets",encode_routes(nets)}};
        rec["disconnected"]=std::count_if(nets.begin(),nets.end(),[](const auto& net){return !net.connected;});
        publish(file,rec.dump());
    }
    static Path sat_file(const Path& dir,const Placement& p) {
        return dir.empty()?Path{}:dir/(mode(p)+"-sat.json");
    }
    static bool proved_unsat(const Path& path) {
        return !path.empty() && std::filesystem::exists(path) && Json::parse(contents(path)).at("unsat")==true;
    }
    static void sat_result(const Path& file,bool unsat,int status,double seconds,const std::string& detail) {
        if (!file.empty()) publish(file,Json({{"unsat",unsat},{"status",status},{"seconds",seconds},{"detail",detail}}).dump());
    }
};
}
