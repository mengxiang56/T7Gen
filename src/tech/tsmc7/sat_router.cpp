#include "tech/tsmc7/sat_router.hpp"
#include "nlohmann/json.hpp"
#include <cerrno>
#include <csignal>
#include <fstream>
#include <iostream>
#include <thread>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace stdgen::n7 {
namespace {
using Json=nlohmann::json;
using Clock=std::chrono::steady_clock;
namespace fs=std::filesystem;
struct Scratch {
    fs::path path;
    Scratch() {
        auto pattern=(fs::temp_directory_path()/"mgen-sat-XXXXXX").string();
        if (!mkdtemp(pattern.data())) throw std::runtime_error("cannot create SAT work directory");
        path=pattern;
    }
    ~Scratch() {std::error_code ec;fs::remove_all(path,ec);}
};
void check(bool ok,const char* reason) { if (!ok) throw std::runtime_error(reason); }

// Keep geometry in native half-nm units, using vg_edge for every graph.
// Vertex i in the reflected copy has the same family as i in the cell,
// but the two vertices may take independent masks in the joined layout.
struct ColorVertex {GateVia via; int id;};
// Maximum vg_edge projection/corner reach plus two rail half-widths.
constexpr int color_reach=218+2*20;
using ColorEdges=std::set<std::pair<int,int>>;
ColorEdges color_edges(std::vector<ColorVertex> holes) {
    std::sort(holes.begin(),holes.end(),[](auto a,auto b){return a.via.cx<b.via.cx;});
    ColorEdges edges;
    for (size_t i=0;i<holes.size();++i) for (size_t j=i+1;j<holes.size();++j) {
        const auto a=holes[i],b=holes[j];
        if (b.via.cx-a.via.cx>=color_reach) break;
        if (vg_edge(a.via,b.via)) edges.insert(std::minmax(a.id,b.id));
    }
    return edges;
}

Json color_graph(const GateContext& ctx,const std::vector<std::pair<int,GateVia>>& sites) {
    std::vector<ColorVertex> base;
    std::vector<int> owners;
    for (auto [id,via]:sites) {
        base.push_back({via,int(base.size())});
        owners.push_back(id);
    }
    for (auto rail:ctx.rails) {
        base.push_back({rail,int(base.size())});
        owners.push_back(-1);
    }
    const auto edges=color_edges(base);
    Json scenarios=Json::array();
    // Send changes to the base graph, so consecutive tap phases only cost
    // space proportional to their local interactions.
    auto join=[&](int seam,std::vector<ColorVertex> joined,std::vector<ColorVertex> other,
                  const ColorEdges& original,bool mirror) {
        for (auto b:other) {
            auto matched=joined.end();
            if (b.via.hx==20 && std::abs(b.via.cy-seam)==34)
                matched=std::find_if(joined.begin(),joined.end(),[&](const auto& a){
                    return a.via.hx==20 && a.via.cx==b.via.cx && a.via.cy+b.via.cy==2*seam && a.via.cy!=b.via.cy;
                });
            if (matched==joined.end()) joined.push_back(b);
            else {matched->via.cy=seam;matched->via.hy=54;}
        }
        auto actual=color_edges(std::move(joined));
        ColorEdges normal=original,added,removed;
        if (mirror) for (auto [a,b]:edges)
            normal.emplace(a+base.size(),b+base.size());
        std::set_difference(actual.begin(),actual.end(),normal.begin(),normal.end(),std::inserter(added,added.end()));
        if (added.empty()) return; // Disjoint copies of a colorable base remain colorable.
        std::set_difference(normal.begin(),normal.end(),actual.begin(),actual.end(),std::inserter(removed,removed.end()));
        scenarios.push_back({mirror,added,removed});
    };
    auto by_x=base;
    std::sort(by_x.begin(),by_x.end(),[](auto a,auto b){return a.via.cx<b.via.cx;});
    for (int seam:{0,height}) {
        for (bool flip:{false,true}) {
            auto copy=base;
            for (auto& v:copy) {
                if (flip) v.via.cx=ctx.w-v.via.cx;
                v.via.cy=2*seam-v.via.cy;
                v.id+=base.size();
            }
            join(seam,base,std::move(copy),edges,true);
        }
        // GateContext(row) in draw_devices uses the ordinary two-tap neighbor.
        const int outer=seam==0 ? -34 : height+34;
        for (int cx=-pitch;cx<=ctx.w;cx+=pitch) {
            // Only the new taps and the rails they merge can change edges.
            auto begin=std::lower_bound(by_x.begin(),by_x.end(),cx-color_reach,
                                        [](auto a,int left){return a.via.cx<left;});
            auto end=std::upper_bound(begin,by_x.end(),cx+pitch+color_reach,
                                      [](int right,auto a){return right<a.via.cx;});
            std::vector<ColorVertex> local(begin,end);
            auto original=color_edges(local);
            join(seam,std::move(local),{{{cx,outer,20,20},int(base.size())},
                                       {{cx+pitch,outer,20,20},int(base.size())+1}},original,false);
        }
    }
    return {{"sites",owners},{"edges",edges},{"seams",scenarios}};
}

Json request(const SatGrid& g) {
    Json q={{"version",2},{"width",g.width},{"rows",g.rows},{"last",g.last_column},
            {"planned",g.plan_contacts},{"cpo_pairs",g.cpo_pairs},{"edges",g.edges},{"conflicts",g.conflicts}};
    std::vector<std::vector<std::pair<int,GateVia>>> contacts(g.rows);
    for (auto& [i,s]:g.sites) {
        auto b=s.box;auto p=s.point;
        if (p.z==0) contacts.at(p.y/18/12).push_back({i,{x(p.col),y(local_track(p.y/18)),16,16}});
        q["sites"].push_back({i,p.col,p.y/18,p.z,b.layer,b.mask,b.left,b.bottom,b.right,b.top});
    }
    for (int r=0;r<g.rows;++r) q["contact_rows"].push_back(color_graph(g.contact_rows.at(r),contacts[r]));
    for (auto& n:g.nets) q["nets"].push_back({n.name,n.port,n.groups});
    if (g.window) {
        const auto& w=*g.window;
        Json cuts=Json::array();
        for (auto [pos,value]:w.cuts) cuts.push_back({pos.first,pos.second,value});
        q["window_repair"]={{"owners",w.owners},{"pins",w.pins},{"offsets",w.offsets},
                            {"cuts",cuts},{"frozen",w.frozen}};
    }
    return q;
}

// Reconstruct routes only from live, adjacent grid resources. Include the
// equipotential hubs of the fixed devices when testing actual rooted reach.
SatRoute decode(const SatGrid& g,const Json& response) {
    SatRoute out;
    check(response.at("version")==2,"SAT protocol version");
    auto status=response.at("status").get<std::string>();
    out.detail=response.value("detail",status);
    if (status!="sat") {
        out.status=status=="unsat"?SatStatus::Unsat:status=="timeout"?SatStatus::Timeout:SatStatus::Error;
        return out;
    }
    const auto& nets=response.at("nets");
    check(nets.is_array() && nets.size()==g.nets.size(),"SAT net count");
    out.rows.resize(g.rows);
    std::map<int,int> owner;
    std::map<int,Rectangle> shifted;
    std::vector<std::map<int,std::map<int,int>>> metal(g.rows);
    for (size_t i=0;i<nets.size();++i) {
        const auto& job=g.nets[i];const auto& rec=nets.at(i);
        auto selected=rec.at("sites").get<std::set<int>>();
        check(!selected.empty() && rec.at("name")==job.name,"wrong or empty SAT net");
        std::map<int,std::vector<int>> adj;
        NetRoute net{job.name,{},{},{0,0,-1,-1},true};
        std::set<int> contacts;
        for (auto& group:job.groups) {
            int first=-1;
            for (int v:group) if (selected.count(v)) {
                contacts.insert(v);
                if (first<0) first=v;
                else {adj[first].push_back(v);adj[v].push_back(first);}
            }
            check(first>=0,"SAT missed a terminal group");
        }
        for (int v:selected) {
            check(owner.emplace(v,i).second,"shared SAT site");
            auto p=g.sites.at(v).point;
            int t=p.y/18,r=t/12,local=local_track(t);
            if (p.z==5) {
                const auto& b=g.sites.at(v).box;
                check(b.left>=0 && b.right<=g.width && b.right-b.left>=368,"M2 pad extent");
            }
            if (p.z==0) {
                check(contacts.count(v),"foreign device contact");net.terminals.push_back(p);
            }
            if (p.z==1 || p.z==2) {
                auto [it,ok]=metal[r][local].emplace(p.col,i);
                check(ok || it->second==int(i),"foreign M0 landing");
            }
            if (p.z==2 || p.z==4)
                check(selected.count(v-1) && selected.count(v+1),"dangling SAT via");
            if (p.z==2) {
                int shift=rec.at("shifts").at(std::to_string(v)).get<int>();
                check(shift==0 || std::abs(shift)==5,"invalid VIA0 shift");
                out.rows[r].via_offsets.emplace(std::make_pair(p.col,local),shift);
                auto b=g.sites.at(v).box;b.left+=shift;b.right+=shift;shifted.emplace(v,b);
            }
        }
        for (auto [a,b]:g.edges) if (selected.count(a) && selected.count(b)) {
            adj[a].push_back(b);adj[b].push_back(a);
            net.edges.emplace_back(g.sites.at(a).point,g.sites.at(b).point);
        }
        std::set<int> reached;std::vector<int> work{*selected.begin()};
        while (!work.empty()) {
            int v=work.back();work.pop_back();
            if (reached.insert(v).second) for (int w:adj[v]) work.push_back(w);
        }
        check(reached==selected && !net.edges.empty(),"unrooted SAT route");
        int pin=rec.at("pin");
        if (job.port) {
            check(selected.count(pin) && g.sites.at(pin).point.z==3,"invalid SAT pin");
            net.pin=g.sites.at(pin).point;
        } else check(pin==-1,"unexpected SAT pin");
        out.tracks.push_back(std::move(net));
    }
    for (auto [a,b]:g.cpo_pairs) check(!owner.count(a) || !owner.count(b),"CPO.R.7 double MP");
    for (auto [a,b,different,same]:g.conflicts) if (owner.count(a) && owner.count(b))
        check(!(owner[a]==owner[b]?same:different),"SAT halo conflict");
    for (auto a=shifted.begin();a!=shifted.end();++a) for (auto b=shifted.begin();b!=a;++b) {
        auto& ma=g.sites.at(a->first+1).box;auto& mb=g.sites.at(b->first+1).box;
        check(!track_conflict(a->second,b->second,owner[a->first]==owner[b->first]?NetRelation::Same:NetRelation::Different,
                              &ma,&mb),"shifted VIA0 spacing");
    }
    std::vector<std::map<std::pair<int,int>,std::set<int>>> patterns(g.rows);
    for (auto [t,c]:response.at("cuts").get<std::vector<std::pair<int,int>>>()) {
        check(t>=0 && t<g.rows*12 && signal_track(t) && c>=0 && c<=g.last_column,"invalid CM0 location");
        int r=t/12,lt=local_track(t),center=x(c);
        check(!metal[r][lt].count(c),"CM0 cuts occupied M0");
        check(patterns[r][{m0_mask(lt),center}].insert(lt).second,"duplicate CM0");
        out.rows[r].cuts.push_back({lt,center});
    }
    for (int r=0;r<g.rows;++r) {
        auto& plan=out.rows[r];
        for (auto& [lt,axis]:metal[r]) {
            for (auto i=axis.begin();i!=axis.end();++i) {
                auto j=std::next(i);if (j==axis.end() || i->second==j->second) continue;
                check(std::any_of(plan.cuts.begin(),plan.cuts.end(),[&](Cut cut){
                    return cut.track==lt && cut.center>x(i->first) && cut.center<x(j->first);
                }),"no CM0 between different owners");
            }
        }
        for (auto cut:plan.cuts) for (auto [site,d]:plan.via_offsets)
            check(site.second!=cut.track || std::abs(x(site.first)+d-cut.center)>=62,"VIA0-CM0 spacing");
        for (auto& [key,tracks]:patterns[r]) {
            auto [mask,c]=key;bool long_b=mask==256 && tracks.size()==2;
            int edge=std::min(c,g.width-c);
            check(edge>=228 || (long_b && edge==171),"CM0 edge spacing");
            for (auto& [other,group]:patterns[r]) if (other.first==mask && other.second<c)
                check(c-other.second>=228 || (long_b && group.size()==2 && c-other.second==171),"CM0 pair spacing");
        }
    }
    if (g.window) {
        const auto& w=*g.window;
        for (auto [v,i]:w.owners) check(owner.count(v) && owner.at(v)==i,"lost frozen site");
        for (auto [v,i]:owner) if (w.frozen.count(i))
            check(w.owners.count(v) && w.owners.at(v)==i,"extended frozen conductor");
        for (auto [v,d]:w.offsets) {
            const auto pt=g.sites.at(v).point;
            check(out.rows.at(pt.y/18/12).via_shift(pt.col,local_track(pt.y/18))==d,"moved frozen VIA0");
        }
        for (auto [pos,expected]:w.cuts) {
            auto [t,c]=pos;
            const auto& cuts=out.rows.at(t/12).cuts;
            bool present=std::any_of(cuts.begin(),cuts.end(),[&](Cut k){return k.track==local_track(t) && k.center==x(c);});
            check(expected==present,"changed frozen CM0");
        }
        for (auto [i,v]:w.pins) check(nets.at(i).at("pin")==v,"moved frozen pin");
    }
    out.status=SatStatus::Sat;
    return out;
}
}

SatRoute solve_sat(const SatGrid& g,Clock::time_point deadline,const std::atomic<bool>* cancel) {
    SatRoute result;
    auto cancelled=[&]{return cancel && cancel->load(std::memory_order_relaxed);};
    const SatRoute stopped{SatStatus::Timeout,"cancelled",{},{}};
    try {
        if (cancelled()) return stopped;
        if (g.nets.empty()) {result.status=SatStatus::Unsupported;result.detail="empty routing graph";return result;}
        if (Clock::now()>=deadline) {result.status=SatStatus::Timeout;result.detail="SAT deadline expired";return result;}
        Scratch tmp;
        auto worker=fs::read_symlink("/proc/self/exe").parent_path()/"h240_sat"/"worker.py";
        check(fs::is_regular_file(worker),"SAT worker missing beside MGen");
        auto in=tmp.path/"input.json",out=tmp.path/"output.json";
        std::ofstream file(in);file.exceptions(std::ios::badbit|std::ios::failbit);
        file<<request(g);file.close();
        if (cancelled()) return stopped;
        const auto pid=fork();check(pid>=0,"cannot fork SAT worker");
        if (pid==0) {
            setpgid(0,0);prctl(PR_SET_PDEATHSIG,SIGKILL);
            execlp("python3","python3","-B",worker.c_str(),in.c_str(),out.c_str(),static_cast<char*>(nullptr));
            _exit(127);
        }
        setpgid(pid,pid);
        int status=0;
        for (;;) {
            const bool stop=cancelled();
            if (!stop) {
                auto rc=waitpid(pid,&status,WNOHANG);
                if (rc==pid) break;
                if (rc<0 && errno!=EINTR) throw std::runtime_error("SAT waitpid failed");
            }
            if (stop || Clock::now()>=deadline) {
                kill(-pid,SIGKILL);
                while (waitpid(pid,&status,0)<0 && errno==EINTR) {}
                return stop ? stopped : SatRoute{SatStatus::Timeout,"subprocess wall deadline",{},{}};
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        check(WIFEXITED(status) && WEXITSTATUS(status)==0,"SAT worker exited abnormally");
        check(fs::file_size(out)<(64u<<20),"oversized SAT response");
        return decode(g,Json::parse(std::ifstream(out)));
    } catch (const std::exception& ex) {
        result.detail=ex.what();return result;
    }
}
}
