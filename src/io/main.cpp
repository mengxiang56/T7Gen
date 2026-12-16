#include "core.hpp"
#include "io/candidate_snapshot.hpp"
#include "placement/row_trails.hpp"
#include "tech/tsmc7/grid.hpp"
#include "tech/tsmc7/paired_diffusion.hpp"
#include "tech/tsmc7/islands.hpp"
#include "tech/tsmc7/channel.hpp"
#include "tech/tsmc7/multirow.hpp"
#include "routing/single_row_search.hpp"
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
#include <map>
#include <set>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace {
// Import legacy CLI settings once, before starting workers. An explicit
// T7GEN_ setting (including an empty one) always takes precedence.
void import_legacy_environment() {
    std::map<std::string,std::string> settings;
    for (auto it=environ; *it; ++it) {
        const std::string_view entry(*it);
        const auto equal=entry.find('=');
        if (equal==entry.npos) continue;
        for (std::string_view prefix:{"MGEN_","STDGEN_"}) {
            if (entry.substr(0,prefix.size())==prefix)
                settings.emplace("T7GEN_"+std::string(entry.substr(prefix.size(),equal-prefix.size())),
                                 entry.substr(equal+1));
        }
    }
    for (const auto& item:settings)
        if (setenv(item.first.c_str(),item.second.c_str(),0)!=0)
            throw std::runtime_error("cannot import "+item.first);
}

constexpr auto nm_limit = std::numeric_limits<std::int32_t>::max()/4;
constexpr int cpp_nm = t7gen::n7::pitch/2;

template<class T>
T field(const nlohmann::json& root, const char* group, const char* key, T fallback) {
    auto parent = root.find(group);
    if (parent == root.end() || !parent->is_object()) return fallback;
    return parent->value(key, fallback);
}

// Only device ownership comes from the sidecar. All nets and terminal
// roles, including signals internalized by fusion, come from the CDL.
void read_instances(t7gen::Cell& cell,const std::string& path) {
    std::ifstream stream(path);
    if (!stream) throw std::runtime_error("cannot open fusion map: "+path);
    nlohmann::json map;
    stream >> map;
    if (map.at("cell")!=cell.name || !map.at("instances").is_array())
        throw std::runtime_error("fusion map does not describe the selected cell");
    std::map<std::string,size_t> unused;
    for (size_t i=0;i<cell.devices.size();++i) unused.emplace(cell.devices[i].name,i);
    for (const auto& instance:map.at("instances")) {
        const auto& devices=instance.at("devices");
        if (!devices.is_array() || devices.empty()) throw std::runtime_error("empty or invalid fusion instance");
        auto& group=cell.instances.emplace_back();
        for (const auto& item:devices) {
            const auto& name=item.get_ref<const std::string&>();
            auto it=unused.find(name);
            if (it==unused.end()) throw std::runtime_error("unknown or duplicate fusion device: "+name);
            group.push_back(it->second);
            unused.erase(it);
        }
    }
    if (!unused.empty()) throw std::runtime_error("unassigned fusion device: "+unused.begin()->first);
}

t7gen::Config load_config(const char* path) {
    std::ifstream input(path);
    if (!input) throw std::runtime_error(std::string("cannot open JSON configuration: ") + path);
    nlohmann::json root;
    input >> root;
    t7gen::Config c;
    const auto technology = root.value("technology", std::string(c.technology));
    if (technology != c.technology)
        throw std::runtime_error("unknown technology: " + technology);
    auto integer = [&](const char* name) {return field(root, "para", name, 0);};
    c.cdl = field(root, "paths", "cdlPath", std::string{});
    c.output = field(root, "paths", "outputPath", std::string{});
    c.rows = integer("NUM_ROWS");
    if (c.rows < 1) throw std::runtime_error("NUM_ROWS must be positive");
    const auto tap_rows=field(root,"para","H240_GATE_TAP_ROWS",nlohmann::json(0));
    if (!tap_rows.is_number_integer() || tap_rows<0 || tap_rows>c.rows)
        throw std::runtime_error("H240_GATE_TAP_ROWS must be an integer from 0 to NUM_ROWS");
    c.gate_tap_rows=tap_rows.get<int>();
    if (std::int64_t(c.rows)*(t7gen::n7::height/2) > nm_limit)
        throw std::runtime_error("cell height exceeds 32-bit GDS database coordinates");
    const auto cpp=integer("CPP"), lg=integer("LG");
    if ((cpp && cpp!=cpp_nm) || (lg && lg!=8))
        throw std::runtime_error("H240 requires CPP=57 and LG=8");
    const int limit=c.max_generation_seconds;
    const auto seconds=field(root,"para","H240_SECONDS",nlohmann::json(c.max_generation_seconds));
    constexpr int minimum=0;
    if (!seconds.is_number_integer() || seconds<minimum || seconds>limit)
        throw std::runtime_error("H240_SECONDS outside "+std::to_string(minimum)+".."+std::to_string(limit));
    c.seconds=seconds.get<int>();
    c.h240_lef_kit=field(root,"paths","h240LefKit",std::string{});
    c.h240_powered_verilog=field(root,"paths","h240PoweredVerilog",std::string{});
    c.fusion_map=field(root,"paths","h240FusionMap",std::string{});
    if (!c.h240_powered_verilog.empty()) {
        if (c.h240_lef_kit.empty())
            throw std::runtime_error("paths.h240PoweredVerilog requires paths.h240LefKit");
        if (!std::filesystem::is_regular_file(c.h240_powered_verilog))
            throw std::runtime_error("missing powered Verilog interface: "+c.h240_powered_verilog);
    }
    if (c.rows>1) {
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
    return c;
}

void export_macro(const t7gen::Cell& cell,const t7gen::Config& cfg) {
    namespace fs=std::filesystem;
    const auto stem=fs::absolute(cfg.output.string()+cell.name);
    auto dir=stem.string()+".abstract";
    auto script=fs::read_symlink("/proc/self/exe").parent_path()/"h240_lef"/"prepare_routed_fixture.py";
    auto gds=stem.string()+".gds2";
    const auto ports=nlohmann::json(cell.pins).dump();
    auto pid=fork();
    if (pid<0) throw std::runtime_error("cannot launch LEF exporter");
    if (!pid) {
        const auto& interface=cfg.h240_powered_verilog;
        execlp("python3","python3","-B",script.c_str(),cfg.h240_lef_kit.c_str(),
               gds.c_str(),dir.c_str(),"--abstract-only","--ports-json",ports.c_str(),
               interface.empty()?nullptr:"--powered-verilog",interface.c_str(),
               static_cast<char*>(nullptr));
        _exit(127);
    }
    int status=0;
    while (waitpid(pid,&status,0)<0) if (errno!=EINTR) throw std::runtime_error("LEF exporter wait failed");
    if (!WIFEXITED(status) || WEXITSTATUS(status)!=0) throw std::runtime_error("H240 LEF export failed");
    fs::copy_file(fs::path(dir)/"generated-macro.lef",stem.string()+".lef",fs::copy_options::overwrite_existing);
}

void print_layout(const t7gen::Placement& layout) {
    std::vector<std::vector<std::string>> sites(2,
        std::vector<std::string>(layout.width + 1, "<blank>"));
    std::size_t field_width = 7;
    for (const auto* devices : {&layout.n, &layout.p}) {
        for (const auto& d : *devices) {
            auto& stripe = sites.at(d.fet.pmos);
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
        if (argc != 3) throw std::runtime_error("usage: T7Gen CONFIG.json CELL_INDEX");
        import_legacy_environment();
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
            constexpr char message[]="T7Gen: cell generation wall-clock budget expired\n";
            (void)!write(STDERR_FILENO,message,sizeof(message)-1);
            _exit(124);
        });
        cfg.start_budget();
        // Allow cooperative search to unwind and publish its verified result.
        alarm(cfg.seconds ? cfg.seconds+1 : 0);
        std::cout << cfg.cdl.string() << "\noutput at " << cfg.output.string() << '\n';
        auto cells = t7gen::read_cdl(cfg.cdl);
        if (index >= cells.size())
            throw std::runtime_error("cell index outside input netlist");
        auto& cell = cells[index];
        if (cell.name.empty() || std::filesystem::path(cell.name).filename() != cell.name)
            throw std::runtime_error("invalid cell name for GDS file");
        std::cout << cell.name << '\n';
        t7gen::validate_n7(cell);
        if (!cfg.fusion_map.empty()) read_instances(cell,cfg.fusion_map);
        std::optional<t7gen::CandidateSnapshots> snapshots;
        const auto* capture=std::getenv("T7GEN_SNAPSHOT_DIR");
        const auto* replay=std::getenv("T7GEN_RECHECK");
        if ((capture && *capture) || (replay && *replay)) {
            snapshots.emplace(cfg,argv[1],index);
            cfg.snapshots=&*snapshots;
            if (replay && *replay) {
                snapshots->recheck(cell,cfg,replay);
                return 0;
            }
        }
        // outputPath may include a filename prefix. Create only the parent
        // of the actual file, before spending the search budget.
        const auto parent=std::filesystem::path(cfg.output.string()+cell.name+".gds2").parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent);
        if (cfg.rows>1) {
            t7gen::n7::generate_native_rows(cell,cfg);
            if (!cfg.h240_lef_kit.empty()) export_macro(cell,cfg);
            return 0;
        }
        std::vector<t7gen::NetRoute> routes;
        std::vector<t7gen::H240Candidate> candidates;
        auto* alternatives=cfg.emit_route_alternatives ? &candidates : nullptr;
        t7gen::Placement layout{{},{},0};
        bool routed=false;
        std::optional<t7gen::n7::RowGeometry> single_geometry;
        // Probe continuous, aligned stacks before an expensive whole-block
        // solve. Only an electrically routed, physically checked order wins.
        if (!alternatives && !cfg.fixed_width_nm && cell.devices.size()>24) {
            auto probe=cfg;
            const auto now=t7gen::Config::Clock::now();
            probe.deadline=now+std::chrono::seconds(15);
            if (cfg.seconds) probe.deadline=std::min(probe.deadline,now+(cfg.deadline-now)/8);
            auto stacks=t7gen::placement::stack_trail_candidates(cell,probe,{probe.deadline,{}});
            if (!stacks.empty()) {
                layout=stacks.front();
                std::cout<<"H240 stack trails: "<<stacks.size()<<" orders\n";
                single_geometry=t7gen::route_single_row_blocks(cell,probe,stacks,layout,routes);
                routed=bool(single_geometry);
            }
        }
        std::vector<std::string> width_steps;
        // Small H240 cells keep the established small-order search. For larger
        // problems only commit to the fast placement if it also routes at bound.
        if (!routed && cell.devices.size()>24) {
            if ((cell.devices.size()/2ULL+2)*cpp_nm+128 > nm_limit)
                throw std::runtime_error("cell width exceeds 32-bit GDS database coordinates");
            for (bool rail_start:{false,true}) {
                auto compact=t7gen::n7::paired_diffusion(cell,rail_start);
                if (!compact) continue;
                layout=std::move(*compact);
                std::cout<<"H240 paired diffusion: "<<t7gen::n7::width(layout)/2<<" nm\n";
                auto probe=cfg;
                if (cfg.seconds) {
                    const auto now=t7gen::Config::Clock::now();
                    probe.deadline=now+(cfg.deadline-now)/4;
                }
                routes=t7gen::route_h240(cell,layout,probe,alternatives,true);
                routed=!routes.empty();
                if (routed) break;
            }
        }
        if (!routed && cfg.complex_channel && cell.devices.size()>24 &&
            t7gen::n7::diffusion_lower_bound(cell)>(int(cell.devices.size()/2)+2)*t7gen::n7::pitch) {
            routed=t7gen::n7::search_channel(cell,cfg,layout,routes,cfg.save_width_steps ? &width_steps : nullptr);
            if (routed && alternatives) alternatives->push_back({layout,routes,int(t7gen::n7::TopMetal(routes,t7gen::n7::width(layout)).bars.size())});
        }
        std::vector<t7gen::Placement> block_orders;
        t7gen::PlacementFeedback budget{cfg.deadline,{}};
        if (!routed) layout=t7gen::place(cell,cfg,&budget,alternatives ? nullptr : &block_orders);
        const auto x_extent = (layout.width / 2LL + 2) * cpp_nm + 128;
        if (x_extent > nm_limit)
            throw std::runtime_error("cell width exceeds 32-bit GDS database coordinates");
        if (!block_orders.empty())
            single_geometry=t7gen::route_single_row_blocks(cell,cfg,block_orders,layout,routes);
        if (!routed && !single_geometry) {
            auto* verified=block_orders.empty() ? nullptr : &single_geometry.emplace();
            routes=t7gen::route_h240(cell,layout,cfg,alternatives,false,verified);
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
        std::cout << "Cell width: " << (layout.reported_width < 0 ? layout.width : layout.reported_width)
                  << "\nPlacement: " << cell.name << '\n';
        print_layout(layout);
        bool failed = false;
        for (std::size_t i = 0; i < routes.size(); ++i) {
            std::cout << i << " : " << routes[i].name << " - " << int(routes[i].connected) << '\n';
            failed |= !routes[i].connected;
        }
        if (failed) std::cout << "############Failed!\n";
        // outputPath is a literal filename prefix, including any trailing slash.
        const auto output = cfg.output.string() + cell.name + ".gds2";
        if (cfg.snapshots)
            cfg.snapshots->observe(cell,cfg,layout,"single",0,0,0,routes,nullptr);
        if (failed) return 255;
        if (single_geometry) t7gen::n7::write_rows(output,cell,*single_geometry);
        else t7gen::write_n7(output,cell,layout,routes);
        if (cfg.emit_route_alternatives) {
            auto prefix=cfg.output.string()+cell.name;
            // Publish the list only after writing every named file.
            std::string manifest;
            for (size_t i=0;i<candidates.size();++i) {
                auto& c=candidates[i];
                int sites=t7gen::n7::width(c.placement)/t7gen::n7::pitch;
                std::string id=i ? "w"+std::to_string(sites)+"-"+std::to_string(i) : "primary";
                auto emit=[&](const std::string& label,bool written=false) {
                    std::string suffix=label=="primary" ? "" : "."+label;
                    if (!written) t7gen::write_n7(prefix+suffix+".gds2",cell,c.placement,c.routes);
                    manifest+=std::to_string(sites)+" "+label+" "+std::to_string(c.jumps)+"\n";
                };
                emit(id,i==0);
                if (c.jumps==1) {
                    auto pins=t7gen::n7::pin_landings(c.placement,c.routes);
                    for (size_t j=0;j<pins.size();++j) {
                        c.placement.pin_landing=pins[j];
                        emit(id+".m2pin-"+std::to_string(j+1));
                    }
                    c.placement.pin_landing={};
                }
                if (c.placement.metal_style!=t7gen::H240MetalStyle::Compact) {
                    c.placement.metal_style=t7gen::H240MetalStyle::Compact;
                    emit(i ? id+".compact" : "compact");
                }
                c.placement.metal_style=t7gen::H240MetalStyle::ExtendedPins;
                emit(i ? id+".extended" : "extended");
                if (c.jumps==1) {
                    c.placement.metal_style=t7gen::H240MetalStyle::Compact;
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
    } catch (const std::exception& e) {
        std::cerr << "T7Gen: " << e.what() << '\n';
        return 1;
    }
}
