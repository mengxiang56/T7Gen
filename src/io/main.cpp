#include "core.hpp"
#include "tech/tsmc7/grid.hpp"
#include "tech/tsmc7/paired_diffusion.hpp"
#include "tech/tsmc7/islands.hpp"
#include "tech/tsmc7/channel.hpp"
#include "tech/tsmc7/multirow.hpp"
#include "tech/tsmc7/pin_landing.hpp"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <charconv>
#include <csignal>
#include <unistd.h>
#include <sys/wait.h>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <set>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace {
// Config::getValue walks a dotted path; it returns the caller's default when
// an object/key is absent, and uses nlohmann::json's native conversion otherwise.
template<class T>
T field(const nlohmann::json& root, const char* group, const char* key, T fallback) {
    auto parent = root.find(group);
    if (parent == root.end() || !parent->is_object()) return fallback;
    return parent->value(key, fallback);
}

stdgen::Config load_config(const char* path) {
    std::ifstream input(path);
    if (!input) throw std::runtime_error(std::string("cannot open JSON configuration: ") + path);
    nlohmann::json root;
    input >> root;
    auto integer = [&](const char* name) {return field(root, "para", name, 0);};
    stdgen::Config c{field(root, "paths", "cdlPath", std::string{}),
                     field(root, "paths", "outputPath", std::string{}),
                     integer("NUM_ROWS"), integer("GS_RELAX"), integer("VT"), integer("LG"),
                     integer("LEXT"), integer("CPP"), integer("TFIN"), integer("NPPN") == 1};
    c.technology = root.value("technology", std::string("asap7"));
    const int limit=c.max_generation_seconds;
    const auto seconds=field(root,"para","H240_SECONDS",nlohmann::json(c.max_generation_seconds));
    const int minimum=c.rows>1 && c.technology=="tsmc7-h240-p57-svt" ? 0 : 1;
    if (!seconds.is_number_integer() || seconds<minimum || seconds>limit)
        throw std::runtime_error("H240_SECONDS outside "+std::to_string(minimum)+".."+std::to_string(limit));
    c.seconds=seconds.get<int>();
    if (c.technology=="tsmc7-h240-p57-svt")
        c.h240_lef_kit=field(root,"paths","h240LefKit",std::string{});
    if (c.rows>1 && c.technology=="tsmc7-h240-p57-svt") {
        c.global_placer=field(root,"para","H240_GLOBAL_PLACER",c.global_placer);
        if (c.global_placer!="sa" && c.global_placer!="z3")
            throw std::runtime_error("unknown H240_GLOBAL_PLACER: "+c.global_placer);
        auto cap=root.at("para").value("max_metal_layer",nlohmann::json(2));
        if (!cap.is_number_integer() || cap<2 || cap>5)
            throw std::runtime_error("para.max_metal_layer must be an integer from 2 to 5");
        c.max_metal_layer=cap.get<int>();
        c.static_m0_protection=field(root,"para","H240_STATIC_M0_PROTECTION",true);
        const bool legacy_policy=root.at("para").contains("H240_STATIC_M0_PROTECTION");
        const auto router=field(root,"para","H240_ROUTER",std::string("population"));
        if (router!="pathfinder" && router!="population") throw std::runtime_error("unknown H240_ROUTER: "+router);
        if (legacy_policy && router=="pathfinder") throw std::runtime_error("static M0 protection is a population-router policy");
        c.negotiated_routing=router=="pathfinder";
        c.fixed_devices=field(root,"paths","h240FixedDevices",std::string{});
        c.fixed_cpo=field(root,"paths","h240FixedCpo",std::string{});
        if (!c.fixed_cpo.empty() && c.fixed_devices.empty())
            throw std::runtime_error("fixed CPO requires explicit fixed devices");
        c.sat_fallback=field(root,"para","H240_SAT_FALLBACK",false);
        auto bounded=[&](const char* key,int initial,int limit) {
            auto v=field(root,"para",key,nlohmann::json(initial));
            if (!v.is_number_integer() || v<1 || v>limit) throw std::runtime_error(std::string("invalid ")+key);
            return v.get<int>();
        };
        c.sat_seconds=bounded("H240_SAT_SECONDS",180,1800);
        c.sat_top_k=bounded("H240_SAT_TOP_K",3,32);
        if (c.sat_fallback && (c.negotiated_routing || c.max_metal_layer!=2))
            throw std::runtime_error("H240 SAT fallback requires population with M2 cap");
        if (root.at("para").contains("H240_FIXED_WIDTH_NM")) {
            const auto& width=root.at("para").at("H240_FIXED_WIDTH_NM");
            if (!width.is_number_integer() || width<114 || width>1000000 || width.get<int>()%57)
                throw std::runtime_error("H240_FIXED_WIDTH_NM must be a whole number of 57 nm sites, at least 114 nm");
            c.fixed_width_nm=width.get<int>();
        }

    }
    c.save_width_steps=integer("H240_KEEP_WIDTH_STEPS")!=0;
    c.complex_channel=integer("H240_COMPLEX_SEARCH")!=0;
    c.library_neighbors = integer("H240_LIBRARY_NEIGHBORS") != 0;
    c.emit_route_alternatives = integer("H240_ROUTE_ALTERNATIVES") != 0;
    if (c.technology != "asap7" && c.technology != "tsmc7-h240-p57-svt")
        throw std::runtime_error("unknown technology: " + c.technology);
    if (c.rows < 1) throw std::runtime_error("NUM_ROWS must be positive");
    if (c.technology == "asap7" && c.cpp < 2) std::cerr << "MGen: nonpositive or sub-grid CPP produces degenerate physical geometry\n";
    constexpr std::int64_t nm_limit = std::numeric_limits<std::int32_t>::max()/4;
    if (216LL*c.rows + 27 + std::abs(static_cast<long long>(c.tfin)) > nm_limit)
        throw std::runtime_error("cell height exceeds 32-bit GDS database coordinates");
    return c;
}

void export_macro(const stdgen::Cell& cell,const stdgen::Config& cfg) {
    namespace fs=std::filesystem;
    const auto stem=fs::absolute(cfg.output.string()+cell.name);
    auto dir=stem.string()+".abstract";
    auto script=fs::read_symlink("/proc/self/exe").parent_path()/"h240_lef"/"prepare_routed_fixture.py";
    auto gds=stem.string()+".gds2";
    const auto ports=nlohmann::json(cell.pins).dump();
    auto pid=fork();
    if (pid<0) throw std::runtime_error("cannot launch LEF exporter");
    if (!pid) {
        execlp("python3","python3","-B",script.c_str(),cfg.h240_lef_kit.c_str(),gds.c_str(),dir.c_str(),"--abstract-only","--ports-json",ports.c_str(),static_cast<char*>(nullptr));
        _exit(127);
    }
    int status=0;
    while (waitpid(pid,&status,0)<0) if (errno!=EINTR) throw std::runtime_error("LEF exporter wait failed");
    if (!WIFEXITED(status) || WEXITSTATUS(status)!=0) throw std::runtime_error("H240 LEF export failed");
    fs::copy_file(fs::path(dir)/"generated-macro.lef",stem.string()+".lef",fs::copy_options::overwrite_existing);
}

void print_layout(const stdgen::Placement& layout, const stdgen::Config& config) {
    std::vector<std::vector<std::string>> sites(2 * config.rows,
        std::vector<std::string>(layout.width + 1, "<blank>"));
    std::size_t field_width = 7;
    for (const auto* devices : {&layout.n, &layout.p}) {
        for (const auto& d : *devices) {
            const bool p_top = bool(config.nppn) != bool(d.row % 2);
            auto& stripe = sites.at(2 * d.row + (d.fet.pmos == p_top));
            stripe.at(d.x) = d.flipped ? d.fet.source : d.fet.drain;
            stripe.at(d.x + 1) = d.fet.gate;
            stripe.at(d.x + 2) = d.flipped ? d.fet.drain : d.fet.source;
            field_width = std::max({field_width, d.fet.source.size(), d.fet.gate.size(), d.fet.drain.size()});
        }
    }
    for (const auto& stripe : sites) {
        for (const auto& net : stripe) std::cout << std::left << std::setw(field_width + 2) << net;
        std::cout << '\n';
    }
}
}

int main(int argc, char** argv) {
    try {
        if (argc < 3) throw std::runtime_error("usage: MGen CONFIG.json CELL_INDEX [debug]");
        const std::string_view argument(argv[2]);
        std::size_t index{};
        const char* end = argument.data() + argument.size();
        const auto parsed = std::from_chars(argument.data(), end, index);
        if (argument.empty() || parsed.ec != std::errc{} || parsed.ptr != end)
            throw std::runtime_error("invalid cell index: expected a nonnegative decimal integer");
        std::cout << "Config address: " << argv[1] << '\n';
        auto cfg = load_config(argv[1]);
        // Retain the process watchdog for input and for non-cooperative backends.
        std::signal(SIGALRM,[](int) {
            constexpr char message[]="MGen: cell generation wall-clock budget expired\n";
            (void)!write(STDERR_FILENO,message,sizeof(message)-1);
            _exit(124);
        });
        alarm(cfg.seconds);
        std::cout << cfg.cdl.string() << "\noutput at " << cfg.output.string() << '\n';
        auto cells = stdgen::read_cdl(cfg.cdl,cfg.technology=="tsmc7-h240-p57-svt");
        if (index >= cells.size())
            throw std::runtime_error("cell index outside input netlist");
        const auto& cell = cells[index];
        if (cell.name.empty() || std::filesystem::path(cell.name).filename() != cell.name)
            throw std::runtime_error("invalid cell name for GDS file");
        std::cout << cell.name << '\n';
        if (cfg.technology == "tsmc7-h240-p57-svt") {
            if ((cfg.cpp && cfg.cpp != 57) || (cfg.lg && cfg.lg != 8) || argc > 3)
                throw std::runtime_error("H240 requires CPP=57, LG=8 and main GDS output");
            cfg.cpp=57;
            cfg.lg=8;
            cfg.nppn=1;
            stdgen::validate_n7(cell);
            if (cfg.rows>1) {
                // Placement has its own deadline. Allow all independent SAT
                // attempts in the outer fail-safe, including timeout handoff.
                if (cfg.sat_fallback && cfg.seconds)
                    alarm(cfg.seconds + cfg.sat_top_k * (cfg.sat_seconds + 1) + 1);
                stdgen::n7::generate_native_rows(cell,cfg);
                if (!cfg.h240_lef_kit.empty()) export_macro(cell,cfg);
                return 0;
            }
        }
        std::vector<stdgen::NetRoute> routes;
        std::vector<stdgen::H240Candidate> candidates;
        auto* alternatives=cfg.emit_route_alternatives ? &candidates : nullptr;
        stdgen::Placement layout{{},{},0};
        bool routed=false;
        std::vector<std::string> width_steps;
        // Small H240 cells keep the established small-order search. For larger
        // problems only commit to the fast placement if it also routes at bound.
        if (cfg.technology=="tsmc7-h240-p57-svt" && cell.devices.size()>24) {
            if ((cell.devices.size()/2ULL+2)*57+std::abs(static_cast<long long>(cfg.lext))+128 >
                static_cast<unsigned long long>(std::numeric_limits<std::int32_t>::max()/4))
                throw std::runtime_error("cell width exceeds 32-bit GDS database coordinates");
            for (bool rail_start:{false,true}) {
                auto compact=stdgen::n7::paired_diffusion(cell,rail_start);
                if (!compact) continue;
                layout=std::move(*compact);
                std::cout<<"H240 paired diffusion: "<<stdgen::n7::width(layout)/2<<" nm\n";
                routes=stdgen::route_h240(cell,layout,cfg,alternatives,true);
                routed=!routes.empty();
                if (routed) break;
            }
        }
        if (!routed && cfg.complex_channel && cfg.technology=="tsmc7-h240-p57-svt" && cell.devices.size()>24 &&
            stdgen::n7::diffusion_lower_bound(cell)>(int(cell.devices.size()/2)+2)*stdgen::n7::pitch) {
            routed=stdgen::n7::search_channel(cell,cfg,layout,routes,cfg.save_width_steps ? &width_steps : nullptr);
            if (routed && alternatives) alternatives->push_back({layout,routes,int(stdgen::n7::TopMetal(routes,stdgen::n7::width(layout)).bars.size())});
        }
        if (!routed) layout=stdgen::place(cell,cfg);
        const auto magnitude = [](int n) {return std::abs(static_cast<long long>(n));};
        const auto x_extent = (layout.width / 2LL + 2) * magnitude(cfg.cpp)
                            + magnitude(cfg.lg) + magnitude(cfg.lext) + 120;
        if (x_extent > std::numeric_limits<std::int32_t>::max()/4)
            throw std::runtime_error("cell width exceeds 32-bit GDS database coordinates");
        if (cfg.technology == "tsmc7-h240-p57-svt" && !routed) {
            routes = stdgen::route_h240(cell, layout, cfg, alternatives);
        }
        for (const auto* devices : {&layout.n, &layout.p}) {
            std::set<std::pair<int,int>> occupied;
            for (const auto& d:*devices) occupied.emplace(d.row,d.x);
            for (const auto& d : *devices) {
                const auto adjacent = [&](int x) {
                    return occupied.count({d.row,x})!=0;
                };
                std::cout << d.fet.name << " : " << d.x << " - " << std::boolalpha << d.flipped
                          << " - " << adjacent(d.x - 2) << " - " << adjacent(d.x + 2) << '\n';
            }
        }
        std::cout << "Cell width: " << (layout.reported_width < 0 ? layout.width : layout.reported_width) << "\n---SdcPlacement::printResult() : "
                  << cell.name << '\n';
        print_layout(layout, cfg);
        if (cfg.technology == "asap7") routes = stdgen::route(cell, layout, cfg);
        bool failed = false;
        for (std::size_t i = 0; i < routes.size(); ++i) {
            std::cout << i << " : " << routes[i].name << " - " << int(routes[i].connected) << '\n';
            failed |= !routes[i].connected;
        }
        if (failed) std::cout << "############Failed!\n";
        // The original treats outputPath as a literal filename prefix (a trailing slash is significant).
        const auto output = cfg.output.string() + cell.name + ".gds2";
        if (cfg.technology == "tsmc7-h240-p57-svt") {
            if (failed) return 255;
            stdgen::write_n7(output, cell, layout, routes);
            if (cfg.emit_route_alternatives) {
                auto prefix=cfg.output.string()+cell.name;
                // Publish the list only after writing every named file.
                std::string manifest;
                for (size_t i=0;i<candidates.size();++i) {
                    auto& c=candidates[i];
                    int sites=stdgen::n7::width(c.placement)/stdgen::n7::pitch;
                    std::string id=i ? "w"+std::to_string(sites)+"-"+std::to_string(i) : "primary";
                    auto emit=[&](const std::string& label,bool written=false) {
                        std::string suffix=label=="primary" ? "" : "."+label;
                        if (!written) stdgen::write_n7(prefix+suffix+".gds2",cell,c.placement,c.routes);
                        manifest+=std::to_string(sites)+" "+label+" "+std::to_string(c.jumps)+"\n";
                    };
                    emit(id,i==0);
                    if (c.jumps==1) {
                        auto pins=stdgen::n7::pin_landings(c.placement,c.routes);
                        for (size_t j=0;j<pins.size();++j) {
                            c.placement.pin_landing=pins[j];
                            emit(id+".m2pin-"+std::to_string(j+1));
                        }
                        c.placement.pin_landing={};
                    }
                    if (c.placement.metal_style!=stdgen::H240MetalStyle::Compact) {
                        c.placement.metal_style=stdgen::H240MetalStyle::Compact;
                        emit(i ? id+".compact" : "compact");
                    }
                    c.placement.metal_style=stdgen::H240MetalStyle::ExtendedPins;
                    emit(i ? id+".extended" : "extended");
                    if (c.jumps==1) {
                        c.placement.metal_style=stdgen::H240MetalStyle::Compact;
                        const std::pair<int,const char*> tracks[]={
                            {200,".lower"},{280,".upper"},{120,".outer-lower"},{360,".outer-upper"}};
                        for (auto [center,suffix]:tracks) {
                            c.placement.isolated_m2_y=center;
                            emit(id+suffix);
                        }
                    }
                }
                std::ofstream list(prefix+".candidates");
                list.exceptions(std::ios::failbit|std::ios::badbit);
                list<<manifest;
                for (const auto& step:width_steps) list<<step;
                list.close();
            }
            if (!cfg.h240_lef_kit.empty()) export_macro(cell,cfg);
            return 0;
        }
        stdgen::write_gds(output, cell, layout, cfg, routes, argc > 3 || failed);
        return failed ? 255 : 0;
    } catch (const std::exception& e) {
        std::cerr << "MGen: " << e.what() << '\n';
        return 1;
    }
}
