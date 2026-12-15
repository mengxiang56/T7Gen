#include "io/candidate_snapshot.hpp"
#include "placement/route_feedback.hpp"
#include "routing/detail.hpp"
#include "search_log.hpp"
#include "tech/tsmc7/grid.hpp"
#include "tech/tsmc7/search_checkpoint.hpp"
#include "tech/tsmc7/single_row_geometry.hpp"
#include <openssl/sha.h>
#include <cerrno>
#include <charconv>
#include <system_error>

namespace stdgen {
using Json=nlohmann::json;
using Path=std::filesystem::path;
using n7::SearchCheckpoint;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Fet,name,drain,gate,source,bulk,pmos,fins,model,length,other_parameters)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Placed,fet,x,flipped,row)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(H240PinLanding,net,column,track,cy,mask,anchor_col)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Placement,n,p,width,reported_width,inner_access_col,inner_access_track,
    extra_routing_site,m2_jumps,jump_track,metal_style,isolated_m2_y,pin_landing,flexible_contacts,
    plan_contacts,gate_strap_access,signal_bridge_row,md_bridge,bridge_source_n,bridge_source_p,
    packed_rows,extend_pode,cmd_sites,fixed_cpo,diffusion_vg_site,diffusion_vg_sites,gate_vd_columns,
    narrow_m2_tracks,gap_strap,from_row_trails)

namespace {
std::string digest(const std::string& data) {
    unsigned char bytes[SHA256_DIGEST_LENGTH];
    if (!SHA256(reinterpret_cast<const unsigned char*>(data.data()),data.size(),bytes))
        throw std::runtime_error("SHA-256 unavailable");
    std::ostringstream out;
    out<<std::hex<<std::setfill('0');
    for (auto c:bytes) out<<std::setw(2)<<int(c);
    return out.str();
}

std::string read_bytes(const Path& file) {
    std::ifstream in(file,std::ios::binary);
    if (!in) throw std::runtime_error("cannot read "+file.string());
    return {std::istreambuf_iterator<char>(in),{}};
}

void require(bool ok,const char* reason) {
    if (!ok) throw std::runtime_error(std::string("snapshot mismatch: ")+reason);
}

// A hard link publishes a complete file without replacing a concurrent writer.
// Interrupted temporary files have no .json suffix and are never replay targets.
Path publish(const Path& dir,const std::string& data) {
    const auto dest=dir/(digest(data)+".json");
    auto temp=(dir/".pending-XXXXXX").string();
    int fd=mkstemp(temp.data());
    if (fd<0) throw std::system_error(errno,std::generic_category(),"snapshot create");
    try {
        size_t offset=0;
        while (offset<data.size()) {
            const auto n=write(fd,data.data()+offset,data.size()-offset);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) throw std::system_error(errno,std::generic_category(),"snapshot write");
            offset+=size_t(n);
        }
        if (fsync(fd)) throw std::system_error(errno,std::generic_category(),"snapshot sync");
        if (link(temp.c_str(),dest.c_str())) {
            if (errno!=EEXIST) throw std::system_error(errno,std::generic_category(),"snapshot publish");
            require(read_bytes(dest)==data,"existing object");
        }
    } catch (...) {
        close(fd);
        unlink(temp.c_str());
        throw;
    }
    close(fd);
    unlink(temp.c_str());
    return dest;
}

Json boxes(const n7::RowGeometry& geometry) {
    auto list=Json::array();
    for (auto b:geometry.boxes) list.push_back({b.layer,b.mask,b.left,b.bottom,b.right,b.top});
    return list;
}

Json prepared_state(const Placement& p,const Config& cfg,const n7::RowRouteInputs& input) {
    const auto grid=routing_detail::row_grid(p,cfg,input);
    auto jobs=Json::array();
    for (const auto& job:routing_detail::row_jobs(input)) {
        auto groups=Json::array();
        for (const auto& group:job.contacts) {
            auto sites=Json::array();
            for (auto n:group) sites.push_back({n.col,n.track,n.z});
            groups.push_back(std::move(sites));
        }
        jobs.push_back({{"net",job.name},{"external",job.external},{"groups",std::move(groups)},
                        {"tree",job.spanning_tree},{"virtual",{job.virtual_site.col,job.virtual_site.track,job.virtual_site.z}}});
    }
    std::string evidence;
    auto cut=n7::compulsory_cut_failure(input,evidence);
    return {{"jobs",std::move(jobs)},{"boxes",boxes(routing_detail::row_devices(input))},
            {"grid",{grid.last,grid.top,grid.levels}},{"blocked",grid.blocked},
            {"cpo_pairs",grid.cpo_pairs ? Json(*grid.cpo_pairs):Json::array()},
            {"compulsory_cut_row",cut.value_or(-1)},{"witness",evidence}};
}

Json conflict_sites(const placement::RouteConflict& conflict,bool landings) {
    auto result=Json::array();
    for (const auto& site:conflict.sites) {
        if (site.group.has_value()!=landings) continue;
        result.push_back({site.net,site.group ? Json(*site.group):Json(nullptr),
                          site.col,site.track,site.layer,site.sealed,site.blockers});
    }
    return result;
}

Json resources(const std::vector<NetRoute>& routes) {
    std::map<std::array<int,3>,std::vector<size_t>> occupied;
    std::vector<std::string> missing;
    for (size_t index=0;index<routes.size();++index) {
        const auto& net=routes[index];
        if (!net.connected) missing.push_back(net.name);
        for (auto [a,b]:net.edges) for (auto pt:{a,b}) {
            auto& owners=occupied[{pt.col,pt.y/18,pt.z}];
            if (owners.empty() || owners.back()!=index) owners.push_back(index);
        }
    }
    return {{"missing",missing},{"occupied",occupied}};
}

void validate_placement(const Cell& cell,const Config& cfg,const Placement& p) {
    require(p.width>0 && p.width<=std::numeric_limits<int>::max()/(n7::pitch/2)-8 && p.width%2==0,"width");
    require(p.signal_bridge_row>=-1 && p.signal_bridge_row<cfg.rows,"bridge row");
    std::map<std::string,const Fet*> devices;
    for (const auto& f:cell.devices) devices.emplace(f.name,&f);
    for (const auto* band:{&p.n,&p.p}) {
        std::set<std::pair<int,int>> occupied;
        for (const auto& d:*band) {
            auto it=devices.find(d.fet.name);
            require(it!=devices.end() && Json(*it->second)==Json(d.fet) &&
                    d.fet.pmos==(band==&p.p),"device identity");
            devices.erase(it);
            require(d.row>=0 && d.row<cfg.rows && d.x>=0 && d.x<=p.width-2 && d.x%2==0 &&
                    occupied.emplace(d.row,d.x).second,"device coordinate");
        }
    }
    require(devices.empty(),"missing device");
}

void validate_trees(const std::vector<NetRoute>& routes,const Placement& p,const Config& cfg) {
    const int top=cfg.rows==1 ? 8:12*cfg.rows-2;
    auto point=[&](Point q) {
        require(q.col>=0 && q.col<=n7::last_column(p) && q.x==q.col*(n7::pitch/4) &&
                q.y>=0 && q.y%18==0 && q.y/18<=top && q.z>=0 && q.z<=2*cfg.max_metal_layer+1,
                "route coordinate");
        return std::array<int,3>{q.col,q.y/18,q.z};
    };
    for (const auto& net:routes) {
        if (net.pin.z>=0) point(net.pin);
        for (auto pt:net.terminals) point(pt);
        using Vertex=std::array<int,3>;
        std::set<std::pair<Vertex,Vertex>> edges,branches;
        auto edge=[&](Point a,Point b) {
            auto u=point(a),v=point(b);
            if (v<u) std::swap(u,v);
            return std::make_pair(u,v);
        };
        for (auto [a,b]:net.edges) edges.insert(edge(a,b));
        for (const auto& path:net.paths) {
            require(!path.empty(),"empty branch");
            point(path.front());
            for (size_t i=1;i<path.size();++i) branches.insert(edge(path[i-1],path[i]));
        }
        if (!net.paths.empty()) require(edges==branches,"branch edges");
    }
}

void check_cut_owners(const Json& cuts,const Json& resources,const std::vector<NetRoute>& routes) {
    // A replay reconstructs final occupancy, not the history of pair-window visits.
    for (const auto& site:cuts) {
        require(site.at(1).is_null() && site.at(6).size()==1,"cut witness");
        const Json node={site.at(2),site.at(3),site.at(4)};
        bool found=false;
        for (const auto& entry:resources.at("occupied")) if (entry.at(0)==node)
            for (auto index:entry.at(1)) found|=routes.at(index.get<size_t>()).name==site.at(6).at(0);
        require(found,"cut blocker");
    }
}
}

CandidateSnapshots::CandidateSnapshots(const Config& cfg,const char* config_file,size_t index) {
    if (cfg.rows>1 && (cfg.negotiated_routing || cfg.sat_fallback || !cfg.fixed_devices.empty()))
        throw std::runtime_error("multi-row snapshots require automatic population routing without SAT");
    if (const auto* dir=std::getenv("MGEN_SNAPSHOT_DIR");dir && *dir) {
        directory=dir;
        std::filesystem::create_directories(directory);
    }
    identity=Json{{"schema",2},{"technology",cfg.technology},{"dbu_pm",500},{"track_scale",18},
                  {"rows",cfg.rows},{"cap",cfg.max_metal_layer},{"index",index},
                  {"binary",digest(read_bytes("/proc/self/exe"))},{"cdl",digest(read_bytes(cfg.cdl))},
                  {"config",digest(read_bytes(config_file))}}.dump();
}

void CandidateSnapshots::observe(const Cell& cell,const Config& cfg,const Placement& p,const char* stage,
        unsigned trial,unsigned variant,unsigned seed,const std::vector<NetRoute>& routes,
        const placement::RouteConflict* conflict,const std::vector<NetRoute>* prior,const std::string& parent,
        int step,int option) const {
    try {
        Json rec={{"input",Json::parse(identity)},{"cell",cell.name},{"placement",p},
                  {"stage",stage},{"trial",trial},{"variant",variant},{"route_seed",cfg.rows==1 ? Json(nullptr):Json(seed)},
                  {"step",step},{"option",option},{"source",p.route_seeds ? "tiles":p.from_row_trails ? "trails":"blocks"},
                  {"cpp",n7::width(p)/n7::pitch},{"routes",SearchCheckpoint::encode_routes(routes)},
                  {"resources",resources(routes)},{"parent",parent},{"prepared",nullptr},{"conflict",nullptr},
                  {"prior",prior ? SearchCheckpoint::encode_routes(*prior):Json(nullptr)}};
        for (const char* key:{"STDGEN_SEED","STDGEN_LAYOUT_WORKERS","STDGEN_ROUTE_THREADS"})
            if (const auto* value=std::getenv(key)) rec["environment"][key]=value;
        if (!parent.empty()) rec["retry_ms"]=std::stoi(std::getenv("MGEN_RETRY_MS"));
        if (cfg.rows>1) {
            bool rejected=false;
            auto input=n7::prepare_row_route(cell,p,cfg,rejected);
            require(bool(input),"cannot reconstruct row inputs");
            rec["prepared"]=prepared_state(p,cfg,*input);
        } else if (auto g=n7::single_row_geometry(cell,p,routes)) {
            rec["prepared"]={{"boxes",boxes(*g)}};
        }
        if (conflict)
            rec["conflict"]={{"missing",conflict->missing},{"inherited",conflict->inherited},
                             {"donor_indices",conflict->donor_indices},{"donor_deadline",conflict->donor_deadline},
                             {"landings",conflict_sites(*conflict,true)},{"cuts",conflict_sites(*conflict,false)}};
        const auto file=publish(directory,rec.dump());
        search_log("snapshot stage=",stage," trial=",trial," variant=",variant," cpp=",rec["cpp"],
                   " missing=",rec["resources"]["missing"].size()," file=",file.filename().string());
    } catch (const std::exception& e) {
        search_log("snapshot incomplete stage=",stage," trial=",trial," variant=",variant," error=",e.what());
        if (!parent.empty()) throw;
    }
}

void CandidateSnapshots::recheck(const Cell& cell,const Config& cfg,const Path& file) const {
    const auto bytes=read_bytes(file);
    require(file.filename()==digest(bytes)+".json","object SHA-256");
    const auto rec=Json::parse(bytes);
    require(rec.at("input").dump()==identity && rec.at("cell")==cell.name,"configuration, CDL, build or units");
    const auto p=rec.at("placement").get<Placement>();
    validate_placement(cell,cfg,p);
    require(rec.at("cpp")==n7::width(p)/n7::pitch && Json(p)==rec.at("placement"),"geometry");
    auto routes=SearchCheckpoint::decode_routes(rec.at("routes"));
    validate_trees(routes,p,cfg);
    require(SearchCheckpoint::encode_routes(routes)==rec.at("routes") && rec.at("resources")==resources(routes),"route occupancy");
    if (cfg.rows==1) {
        require(!std::getenv("MGEN_RETRY_MS"),"retry requires a multi-row forest");
        require(rec.at("stage")=="single","single-row stage");
        auto geometry=n7::single_row_geometry(cell,p,routes);
        require(geometry && boxes(*geometry)==rec.at("prepared").at("boxes"),"single-row geometry");
        search_log("snapshot verified single-row geometry cpp=",rec.at("cpp"));
        return;
    }
    const auto stage=rec.at("stage").get<std::string>();
    require(stage=="screen" || stage=="deep" || stage=="feedback" || stage=="retry","stage");
    require(rec.at("trial").get<unsigned>()>0 && rec.at("variant").is_number_unsigned(),"trial identity");
    if (stage=="feedback") require(rec.at("step").get<int>()>=0 && rec.at("option").get<int>()>=0,"feedback identity");
    bool rejected=false;
    auto input=n7::prepare_row_route(cell,p,cfg,rejected);
    require(input && prepared_state(p,cfg,*input)==rec.at("prepared"),"routing grid and terminals");
    const auto& jobs=routing_detail::row_jobs(*input);
    require(!jobs.empty() && routes.size()==jobs.size(),"incomplete forest");
    for (size_t i=0;i<jobs.size();++i) {
        const auto& net=routes[i];
        require(net.name==jobs[i].name,"route identity");
        require(net.connected || (net.edges.empty() && net.terminals.empty() && net.paths.empty() && net.pin.z<0),
                "open route contains geometry");
    }
    placement::RouteConflict checked;
    const auto seed=rec.at("route_seed").get<unsigned>();
    n7::route_whole(cell,p,cfg,seed,cfg.deadline,nullptr,nullptr,nullptr,input,nullptr,
                    n7::RouteEffort::Replay,nullptr,&checked,&routes);
    const auto missing=rec.at("resources").at("missing").size();
    require(checked.missing==missing && checked.inherited+missing==jobs.size(),"unusable tree");
    const auto& conflict=rec.at("conflict");
    if (!conflict.is_null()) {
        require(conflict.at("missing")==missing && conflict.at("landings")==conflict_sites(checked,true),
                "landing conflicts");
        check_cut_owners(conflict.at("cuts"),rec.at("resources"),routes);
        placement::RouteConflict inherited;
        const auto indices=conflict.at("donor_indices").get<std::vector<size_t>>();
        require(indices.size()==conflict.at("inherited"),"donor inventory");
        if (!rec.at("prior").is_null()) {
            auto prior=SearchCheckpoint::decode_routes(rec.at("prior"));
            if (conflict.at("donor_deadline").get<bool>()) {
                // The wider recheck budget can admit more donors. Verify exactly
                // the subset that actually seeded the interrupted attempt.
                std::vector<NetRoute> accepted;
                for (auto i:indices) accepted.push_back(prior.at(i));
                prior=std::move(accepted);
            }
            n7::route_whole(cell,p,cfg,seed,cfg.deadline,nullptr,nullptr,nullptr,input,nullptr,
                            n7::RouteEffort::Replay,nullptr,&inherited,&prior);
            if (!conflict.at("donor_deadline").get<bool>())
                require(inherited.donor_indices==indices,"donor identities");
        }
        require(conflict.at("inherited")==inherited.inherited,"donor replay");
    }
    search_log("snapshot verified stage=",rec.at("stage")," cpp=",rec.at("cpp")," jobs=",jobs.size(),
               " inherited=",checked.inherited," missing=",missing);
    if (const auto* retry=std::getenv("MGEN_RETRY_MS")) {
        int ms=0;
        const std::string token=retry;
        const auto parsed=std::from_chars(token.data(),token.data()+token.size(),ms);
        require(parsed.ec==std::errc{} && parsed.ptr==token.data()+token.size() && ms>0 && ms<=45000 &&
                !directory.empty(),"retry requires 1..45000 ms and a snapshot output directory");
        const auto until=std::min(cfg.deadline,Config::Clock::now()+std::chrono::milliseconds(ms));
        placement::RouteConflict next;
        const auto result=n7::route_whole(cell,p,cfg,seed,until,nullptr,nullptr,nullptr,input,nullptr,
                                          n7::RouteEffort::Deep,nullptr,&next,&routes);
        require(result.size()==jobs.size(),"retry interrupted");
        observe(cell,cfg,p,"retry",rec.at("trial"),rec.at("variant"),seed,result,&next,&routes,file.stem().string());
    }
}
} // namespace stdgen
