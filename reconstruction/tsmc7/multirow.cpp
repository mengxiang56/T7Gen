#include "physical_tracks.hpp"
#include "native_contacts.hpp"
#include "sat_router.hpp"
#include "gate_coloring.hpp"
#include <fstream>
#include <iostream>
#include <limits>
#include <set>
#include <sstream>

namespace stdgen::n7 {
namespace {
using Clock=std::chrono::steady_clock;
int row_y(int r,int local) {return r*height+(r%2 ? height-local:local);}

// Give the whole-cell router two access sites on either side of the devices.
void reserve_access_sites(Placement& p,int rows) {
    if (rows<3) return;
    for (auto band:{&p.n,&p.p})
        for (auto& d:*band) d.x+=4;
    p.width+=8;
}

// Use the 122 x 38 nm FILL3 diffusion geometry (two PODE ends).
// Keep the centre gate floating on both halves of the device row.
bool budget_od(RowGeometry& local,const Placement& row,std::string& failure) {
    int w=width(row);
    for (bool high:{false,true}) {
        int base=high?340:64;
        std::vector<std::pair<int,int>> islands;
        for (auto b:local.boxes) if (b.layer==6 && b.bottom==base)
            islands.emplace_back(b.left,b.right);
        std::sort(islands.begin(),islands.end());
        int left=0;
        auto fill=[&](int stop,bool boundary) {
            for (int gate=57;gate+2*pitch+8<=stop;gate+=pitch) {
                int gap_limit=left && !boundary ? 554 : 49;
                if (stop-left<=gap_limit) break;
                int a=gate-8,b=gate+2*pitch+8;
                if (a<left+(left?92:0) || (!boundary && b>stop-92)) continue;
                // A metal/poly contact on either half of the central gate
                // would turn a filler gate into an active circuit device.
                const int mid=gate+pitch;
                auto active=[&](const Placed& d){return x(d.x+1)==mid;};
                if (std::any_of(row.p.begin(),row.p.end(),active) ||
                    std::any_of(row.n.begin(),row.n.end(),active)) continue;
                local.box(6,0,a,base,b,base+76);
                for (int x0:{gate,gate+2*pitch}) local.box(206,28,x0-8,base,x0+8,base+76);
                left=b;
            }
        };
        for (auto [a,b]:islands) {fill(a,false);left=b;}
        fill(w,true);
        std::vector<std::pair<int,int>> printed;
        for (const auto& b:local.boxes)
            if (b.layer==6 && b.mask==0 && b.bottom==base) printed.emplace_back(b.left,b.right);
        std::sort(printed.begin(),printed.end());
        int end=0;
        for (auto [lo,hi]:printed) {
            if (lo-end>(end ? 554 : 49)) {
                failure="OD band_y_nm="+std::to_string(base/2)+" gap_nm="+
                    std::to_string((lo-end)/2.0)+" at_x_nm="+std::to_string(end/2.0);
                return false;
            }
            end=std::max(end,hi);
        }
        if (printed.empty() || w-end>49) {
            failure="OD right band_y_nm="+std::to_string(base/2)+" edge_x_nm="+
                std::to_string(end/2.0)+" setback_nm="+std::to_string((w-end)/2.0);
            return false;
        }
    }
    return true;
}

std::vector<int> row_offsets(const Placement& p,int r,std::string& failure) {
    auto row=row_view(p,r);
    int lo=p.width,hi=0;
    for (auto band:{&row.n,&row.p}) for (const auto& d:*band) {
        lo=std::min(lo,d.x);hi=std::max(hi,d.x+2);
    }
    std::vector<int> offsets;
    for (int shift=-lo;shift<=p.width-hi;shift+=2) {
        auto test=row;
        RowGeometry g;
        for (auto band:{&test.n,&test.p}) {
            for (auto& d:*band) d.x+=shift;
            const auto columns=stripe(*band);
            int base=band==&test.p ? 340 : 64;
            for (auto it=columns.begin();it!=columns.end();) {
                int first=it->first,last=first;
                while (++it!=columns.end() && it->first==last+1) last=it->first;
                g.box(6,0,x(first)-65,base,x(last)+65,base+76);
            }
        }
        if (budget_od(g,test,failure)) offsets.push_back(shift);
    }
    return offsets;
}

// Fixed FEOL replay never imports contacts or routes. Check every MOS against
// the CDL and reject poly components that cut a device or short unlike gates.
Placement read_fixed_devices(const Cell& cell,const Config& cfg) {
    if (!cfg.fixed_width_nm) throw std::runtime_error("fixed devices require a fixed width");
    Placement p{};p.width=2*(cfg.fixed_width_nm/57-2);
    std::map<std::string,Fet> remaining;
    for (const auto& f:cell.devices) remaining.emplace(f.name,f);
    std::set<std::tuple<int,int,bool>> used;
    std::ifstream input(cfg.fixed_devices);
    if (!input) throw std::runtime_error("cannot open fixed devices");
    std::string line;
    while (std::getline(input,line)) {
        std::istringstream in(line);std::string name,left,gate,right,extra;int row,col;
        if (!(in>>name>>row>>col>>left>>gate>>right) || (in>>extra) || !remaining.count(name))
            throw std::runtime_error("invalid fixed device: "+line);
        auto f=remaining.at(name);remaining.erase(name);
        bool flip=f.source==left;
        if (row<0 || row>=cfg.rows || col<0 || col%2 || col+2>p.width || f.gate!=gate ||
            (flip?f.source:f.drain)!=left || (flip?f.drain:f.source)!=right ||
            !used.emplace(row,col,f.pmos).second) throw std::runtime_error("invalid fixed topology at "+name);
        (f.pmos?p.p:p.n).push_back({f,col,flip,row});
    }
    if (!remaining.empty()) throw std::runtime_error("fixed placement misses devices");
    if (!cfg.fixed_cpo.empty()) {
        std::ifstream mask(cfg.fixed_cpo);
        if (!mask) throw std::runtime_error("cannot open fixed CPO");
        while (std::getline(mask,line)) {
            std::istringstream in(line);std::array<int,4> b;std::string extra;
            if (!(in>>b[0]>>b[1]>>b[2]>>b[3]) || in>>extra ||
                b[0]<0 || b[2]>width(p) || b[2]-b[0]<114 || b[0]%57 || b[2]%57 ||
                b[3]-b[1]!=32 || b[1]<-16 || b[3]>cfg.rows*height+16)
                throw std::runtime_error("invalid fixed CPO: "+line);
            p.fixed_cpo.push_back(b);
        }
        for (int y:{0,cfg.rows*height})
            if (std::find(p.fixed_cpo.begin(),p.fixed_cpo.end(),std::array<int,4>{0,y-16,width(p),y+16})==p.fixed_cpo.end())
                throw std::runtime_error("missing external CPO");
        RowGeometry g;
        for (int cx=57;cx<width(p);cx+=pitch) g.box(17,0,cx-8,0,cx+8,cfg.rows*height);
        for (auto b:p.fixed_cpo) g.box(17,11,b[0],b[1],b[2],b[3]);
        std::map<std::tuple<int,int,int>,std::string> owners;
        for (auto band:{&p.n,&p.p}) for (const auto& d:*band) {
            int cx=x(d.x+1),cy=row_coordinate(d.row,d.fet.pmos?378:102);
            auto spans=conducting_spans(g,17,cx);
            auto span=std::find_if(spans.begin(),spans.end(),[&](auto s){return s.first<=cy-38 && cy+38<=s.second;});
            if (span==spans.end()) throw std::runtime_error("CPO cuts device "+d.fet.name);
            auto [it,added]=owners.emplace(std::make_tuple(cx,span->first,span->second),d.fet.gate);
            if (!added && it->second!=d.fet.gate) throw std::runtime_error("CPO shorts unlike gates");
        }
    }
    return p;
}

bool draw_devices(RowGeometry& geometry,const Placement& p,const Config& cfg,const std::vector<NetRoute>& routes,const std::vector<CutPlan>* solved=nullptr) {
    int w=width(p);
    const auto windows=gate_windows(p,cfg.rows);
    geometry.box(108,0,0,0,w,cfg.rows*height);
    for (int r=0;r<cfg.rows;++r) {
        auto row=row_view(p,r);
        auto nets=device_access(routes,r);
        std::vector<const NetRoute*> owners;
        GateSites md;
        std::vector<GateVia> holes;
        for (const auto& n:nets) {
            owners.push_back(&n);
            for (auto pt:n.terminals) if (!(pt.col%2)) {
                md.emplace_back(pt.col,pt.y/18);
                holes.push_back({x(pt.col),y(pt.y/18),16,16});
            }
        }
        const auto cuts=solved ? solved->at(r) : native_cuts(owners,w);
        if (cuts.violations || !contacts_clear(row,nets) ||
            (row.plan_contacts && contact_window(owners,last_column(row),row.md_bridge).conflicts)) return false;
        auto gates=routed_gates(nets);
        GateContext context(row);
        auto families=assign_gates(context,gates,holes);
        if (families.valid) row.gate_vd_columns=std::move(families.vd);
        else if (!try_md_family(context,gates,md,row)) return false;
        RowGeometry local;
        draw(local,row,nets,&cuts);
        std::string failure;
        if (!budget_od(local,row,failure)) {
            std::cout<<"row="<<r<<" "<<failure<<std::endl;
            return false;
        }
        append_device_row(geometry,local,r,windows,p.fixed_cpo);
        for (auto l:local.labels) {
            if (r && row_y(r,l.y)==r*height) continue;
            geometry.text(l.layer,l.name,l.x,row_y(r,l.y),l.type);
        }
    }
    return terminal_geometry_ok(geometry,routes);
}
// Audit the final physical rectangles, after any access legalization.
bool separate_rails_ok(const RowGeometry& g,const Placement& placement,int rows,std::string& failure) {
    int w=width(placement);
    for (int i=0;i<=rows;++i) {
        int cy=i*height,mask=255+i%2;
        int other_mask=i%2 ? 255 : 256;
        const std::string net=i%2?"VDD":"VSS";
        bool full=false;
        for (const auto& b:g.boxes) {
            if (b.bottom>=cy+60 || b.top<=cy-60 || b.right<=0 || b.left>=w) continue;
            if (b.layer==180 && b.mask==mask && b.left==0 && b.right==w &&
                b.bottom==cy-60 && b.top==cy+60) full=true;
            if ((b.layer==180 && (b.mask==109+i%2 || b.mask==other_mask)) || b.layer==159) {
                failure="cut, opposite mask or VIA0 on "+net+" rail "+std::to_string(i);
                return false;
            }
        }
        int labels=0;
        for (const auto& t:g.labels) if (t.layer==202 && t.type==180 && t.y==cy && t.x>=0 && t.x<=w) {
            if (t.name!=net) {failure="wrong label on rail "+std::to_string(i);return false;}
            ++labels;
        }
        if (!full || labels!=1) {failure="missing/ambiguous rail "+std::to_string(i);return false;}
    }
    for (const auto& b:g.boxes) if (b.layer==159 && (b.bottom<100 || b.top>rows*height-100)) {
        failure="VIA0 violates 50 nm exterior setback";return false;
    }
    for (int r=0;r<rows;++r) {
        const auto row=row_view(placement,r);
        for (bool high:{false,true}) {
            const auto& band=high?row.p:row.n;
            std::set<int> shared;
            for (int gate:RailGateRuns(band).straps) shared.insert(gate+1);
            for (const auto& [col,name]:stripe(band)) {
                if (col%2 || shared.count(col) || name!=(high?"VDD":"VSS")) continue;
                int cx=x(col),cy=row_y(r,high?446:34);
                bool contact=false,extension=false;
                for (const auto& b:g.boxes) if (b.layer==179 && b.left<cx && b.right>cx && b.bottom<cy && b.top>cy) {
                    contact|=b.mask==270;extension|=b.mask==274;
                }
                if (!contact || !extension) {failure="missing "+name+" device contact row="+
                    std::to_string(r)+" x_nm="+std::to_string(cx/2);return false;}
            }
        }
    }
    return true;
}
// A legal site footprint can still merge into an illegal final length.
bool legal_m1_stripes(const RowGeometry& g) {
    std::map<std::tuple<int,int,int>,std::vector<std::pair<int,int>>> stripes;
    for (auto b:g.boxes) if (b.layer==31)
        stripes[{b.mask,b.left,b.right}].emplace_back(b.bottom,b.top);
    for (auto& [axis,segments]:stripes) {
        std::sort(segments.begin(),segments.end());
        auto [lo,hi]=segments.front();
        for (auto [a,b]:segments) {
            if (a>hi) {
                if (!legal_m1_length(hi-lo)) return false;
                lo=a;
            }
            hi=std::max(hi,b);
        }
        if (!legal_m1_length(hi-lo)) return false;
    }
    return true;
}
void draw_routing(RowGeometry& g,const Placement& p,const Config& cfg,const std::vector<NetRoute>& routes) {
    int w=width(p),h=cfg.rows*height;
    for (const auto& n:routes) {
        std::set<std::tuple<int,int,int>> sites;
        for (auto [a,b]:n.edges) for (auto pt:{a,b}) if (pt.z>2) sites.emplace(pt.col,pt.y/18,pt.z);
        for (auto [c,t,z]:sites) {
            auto b=footprint(c,t,z,w,h);
            g.box(b.layer,b.mask,b.left,b.bottom,b.right,b.top);
            if (b.layer==51) g.box(51,250,b.left,b.bottom,b.right,b.top);
        }
        if (n.pin.z==3) g.text(202,n.name,x(n.pin.col),y(n.pin.y/18),31);
    }

}
}

void generate_native_rows(const Cell& cell,const Config& cfg) {
    if (cfg.rows>(std::numeric_limits<int>::max()-height)/height)
        throw std::runtime_error("requested routing grid exceeds supported cell size");
    const auto start=Clock::now();
    const auto deadline=start+std::chrono::seconds(cfg.seconds);
    std::cout<<"cell-budget seconds="<<cfg.seconds<<" rows="<<cfg.rows
             <<" router="<<(cfg.negotiated_routing ? "pathfinder" : "population")<<std::endl;
    double evaluation_seconds=0,route_seconds=0;
    struct Timer {
        double& total;
        Clock::time_point start=Clock::now();
        ~Timer(){total+=std::chrono::duration<double>(Clock::now()-start).count();}
    };
    const std::string prefix=cfg.output.string()+cell.name;
    std::set<std::vector<std::tuple<int,int,bool,std::string,std::string,std::string>>> seen;
    unsigned seed=1;
    if (auto env=std::getenv("STDGEN_SEED")) seed=std::stoul(env);
    unsigned trials=0;
    auto accept=[&](const Placement& p,const std::vector<NetRoute>& routes,const std::vector<CutPlan>* solved,
                    const std::string& id,unsigned route_seed,int cross,const std::set<int>& occupied,bool wrote) {
        int cell_width=width(p);
        RowGeometry g;
        if (!draw_devices(g,p,cfg,routes,solved)) {
            std::cout<<"route rejected by row contact/cut legalization"<<std::endl;
            return wrote;
        }
        draw_routing(g,p,cfg,routes);
        // Verify each modelled transistor on its physical row. Dummy OD
        // and the overall height cannot satisfy the occupancy check.
        std::set<int> printed;
        auto contains=[](const Rectangle& b,int x,int y) {
            return b.left<x && x<b.right && b.bottom<y && y<b.top;
        };
        for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band) {
            int gx=x(d.x+1),gy=row_y(d.row,d.fet.pmos?378:102);
            bool od=false,po=false,pode=false;
            for (auto b:g.boxes) if (contains(b,gx,gy)) {
                od|=b.layer==6 && b.mask==0;
                po|=b.layer==17 && b.mask==0;
                pode|=b.layer==206 && b.mask==28;
            }
            if (!od || !po || pode) throw std::logic_error("missing functional gate on assigned row");
            printed.insert(d.row);
        }
        if (printed!=occupied) throw std::logic_error("row occupancy lost before GDS output");
        auto archive=[&](const RowGeometry& geometry,const std::string& id) {
            std::string failure;
            if (!separate_rails_ok(geometry,p,cfg.rows,failure)) {
                std::cout<<"power rejected "<<id<<" "<<failure<<std::endl; return;
            }
            if (!pin_windows(geometry,cell,cell_width,cfg.rows,failure)) {
                std::cout<<"access rejected "<<id<<" "<<failure<<std::endl;
                return;
            }
            if (!legal_m1_stripes(geometry) || !native_metal_edges_ok(geometry,cell_width,cfg.rows)) {
                std::cout<<"route rejected by merged M1 length check"<<std::endl;
                return;
            }
            std::cout<<"access accepted "<<id<<failure<<std::endl;
            int top=0;
            std::set<std::tuple<int,int,int>> vias;
            for (auto b:geometry.boxes) {
                if (b.layer>=31 && b.layer<=35) top=std::max(top,b.layer-30);
                if ((b.layer>=51 && b.layer<=54) || b.layer==159)
                    vias.emplace(b.layer,(b.left+b.right)/2,(b.bottom+b.top)/2);
            }
            if (top>cfg.max_metal_layer) throw std::logic_error("routed metal exceeds configured cap");
            auto write_candidate=[&](const std::string& path) {
                std::ofstream devices(path+".device-rows");
                devices.exceptions(std::ios::failbit|std::ios::badbit);
                for (auto band:{&p.p,&p.n}) for (const auto& dev:*band)
                    devices<<dev.fet.name<<" "<<dev.row<<"\n";
                devices.close();
                write_rows(path+".gds2",cell,geometry);
            };
            if (!wrote) write_candidate(prefix);
            if (cfg.emit_route_alternatives) write_candidate(prefix+"."+id);
            std::ofstream report(prefix+".candidates",wrote?std::ios::app:std::ios::trunc);
            report.exceptions(std::ios::badbit|std::ios::failbit);
            if (!wrote) report<<cell_width/pitch<<" primary "<<top<<" "<<vias.size()<<" "<<occupied.size()<<" "<<cross<<"\n";
            report<<cell_width/pitch<<" "<<id<<" "<<top<<" "<<vias.size()<<" "<<occupied.size()<<" "<<cross<<"\n";
            wrote=true;
        };
        if (solved) {archive(g,id);return wrote;}
        auto direct=shape_pin_stems(g,cell_width,cfg.rows);
        archive(direct,id+"-stem");
        if (wrote && !cfg.emit_route_alternatives) return true;
        auto access=legalize_row_access(g,cell_width,cfg.rows,
                std::min(deadline,Clock::now()+std::chrono::seconds(3)),route_seed);
        if (access) archive(*access,id+"-access");
        if (!access)
            std::cout<<"access rejected: no verified landing at this placement / rail choice"<<std::endl;
        return wrote;
    };
    struct Retry {
        Placement p;std::string key;
        std::tuple<int,int,int> score;
        unsigned trial,variant;int cross;std::set<int> occupied;
    };
    std::vector<Retry> shortlist;
    const auto reserve=cfg.sat_fallback ? std::min<long long>(cfg.seconds/2,1LL*cfg.sat_seconds*cfg.sat_top_k) : 0;
    const auto population_deadline=deadline-std::chrono::seconds(reserve);
    PlacementFeedback feedback{population_deadline,[&](const Placement& model) {
        Timer evaluate{evaluation_seconds};
        decltype(seen)::key_type key;
        std::map<std::string,std::set<int>> spans;
        std::set<int> occupied;
        for (auto band:{&model.n,&model.p}) for (auto& d:*band) {
            auto& f=d.fet;
            key.emplace_back(d.row,d.x,f.pmos,d.flipped?f.source:f.drain,f.gate,d.flipped?f.drain:f.source);
            occupied.insert(d.row);
            for (auto s:{f.source,f.gate,f.drain}) if (!rail(s)) spans[s].insert(d.row);
        }
        if (occupied.size()!=size_t(cfg.rows) || *occupied.begin()!=0 || *occupied.rbegin()!=cfg.rows-1)
            return false;
        std::sort(key.begin(),key.end());
        if (!seen.insert(key).second) return false;
        int cross=0;
        for (auto& entry:spans) cross+=entry.second.size()>1;
        auto p=model;
        if (cfg.fixed_width_nm) p.width=2*(cfg.fixed_width_nm/57-2);
        else reserve_access_sites(p,cfg.rows);
        std::vector<std::vector<int>> offsets;
        for (int r=0;r<cfg.rows;++r) {
            std::string failure;
            offsets.push_back(row_offsets(p,r,failure));
            if (offsets.back().empty()) {
                std::cout<<"OD placement rejected row="<<r<<" "<<failure<<std::endl;
                return false;
            }
        }
        int cell_width=width(p);
        if (cfg.fixed_width_nm && (cell_width!=2*cfg.fixed_width_nm || model.width>p.width))
            throw std::logic_error("placement exceeds fixed cell width");
        std::cout<<"native-layout trial="<<++trials<<" width_nm="<<cell_width/2<<" requested_rows="<<cfg.rows
                 <<" occupied_rows="<<occupied.size()<<" cross_row_signals="<<cross<<" cap=M"<<cfg.max_metal_layer<<std::endl;
        bool wrote=false;
        auto base=p;
        for (unsigned variant=0;variant<16 && Clock::now()<population_deadline;++variant) {
            p=base;
            unsigned choice=trials+variant/2;
            for (int r=0;r<cfg.rows;++r) {
                const auto& options=offsets[r];
                int shift=cfg.fixed_devices.empty()?options[choice%options.size()]:0;
                if (std::find(options.begin(),options.end(),shift)==options.end()) return false;
                choice/=options.size();
                for (auto band:{&p.n,&p.p}) for (auto& d:*band) if (d.row==r) d.x+=shift;
            }
            p.plan_contacts=(variant%2)!=0;
            auto route_start=Clock::now();
            std::cout<<"route-begin trial="<<trials<<" variant="<<variant<<std::endl;
            bool exhausted=false;
            auto routes=route_whole(cell,p,cfg,seed+variant,std::min(population_deadline,Clock::now()+std::chrono::seconds(5)),
                                    nullptr,cfg.sat_fallback?&exhausted:nullptr);
            auto remember=[&](int missed) {
                if (!cfg.sat_fallback || routes.empty()) return;
                std::string signature;
                for (const auto* band:{&p.n,&p.p}) for (const auto& d:*band)
                    signature+=d.fet.name+"@"+std::to_string(d.x)+","+std::to_string(d.row)+","+std::to_string(d.flipped)+";";
                auto seams=gate_windows(p,cfg.rows);
                int common=0;for (const auto& cols:seams) common+=cols.size();
                Retry entry{p,signature,{missed,-common,!p.plan_contacts},trials,variant,cross,occupied};
                auto prior=std::find_if(shortlist.begin(),shortlist.end(),[&](auto& item){return item.key==signature;});
                if (prior!=shortlist.end()) {
                    if (prior->score<=entry.score) return;
                    shortlist.erase(prior);
                }
                shortlist.push_back(std::move(entry));
                std::stable_sort(shortlist.begin(),shortlist.end(),[](auto& a,auto& b){return a.score<b.score;});
                if (shortlist.size()>size_t(cfg.sat_top_k)) shortlist.pop_back();
            };
            auto missing=std::count_if(routes.begin(),routes.end(),[](const auto& r){return !r.connected;});
            double elapsed=std::chrono::duration<double>(Clock::now()-route_start).count();
            route_seconds+=elapsed;
            std::cout<<"route-result trial="<<trials<<" variant="<<variant<<" seconds="<<elapsed
                     <<" jobs="<<routes.size()<<" disconnected="<<missing<<" missing=";
            for (const auto& route:routes) if (!route.connected) std::cout<<route.name<<',';
            std::cout<<std::endl;
            if (routes.empty() || missing) {
                if (exhausted) remember(missing);
                std::cout<<"route rejected jobs="<<routes.size()<<" disconnected="<<missing<<std::endl;
                continue;
            }
            wrote=accept(p,routes,nullptr,"native-"+std::to_string(trials)+"-"+std::to_string(variant),seed+variant,cross,occupied,wrote);
            if (!wrote) remember(0);
            if (wrote && !cfg.emit_route_alternatives) break;
        }
        return wrote;
    }};
    auto report_time=[&] {
        const double total=std::chrono::duration<double>(Clock::now()-start).count();
        std::cout<<"search-time placement_s="<<total-evaluation_seconds<<" route_s="<<route_seconds
                 <<" other_candidate_s="<<evaluation_seconds-route_seconds<<" total_s="<<total<<std::endl;
    };
    try {
        if (cfg.fixed_devices.empty()) place(cell,cfg,&feedback);
        else if (!feedback.try_route(read_fixed_devices(cell,cfg)))
            throw std::runtime_error("fixed device placement exhausted");
    }
    catch (const std::runtime_error& e) {
        const std::string message=e.what();
        if (shortlist.empty() || (message.find("exhausted")==std::string::npos &&
            message.find("timeout")==std::string::npos && message.find("deadline")==std::string::npos)) {
            report_time();throw;
        }
        bool accepted=false;
        for (auto& item:shortlist) {
            if (Clock::now()>=deadline) break;
            std::cout<<"sat-attempt trial="<<item.trial<<" variant="<<item.variant<<" missing="<<std::get<0>(item.score)
                     <<" common_gates="<<-std::get<1>(item.score)<<std::endl;
            SatRoute result;auto before=Clock::now();
            auto routes=route_whole(cell,item.p,cfg,seed+item.variant,
                std::min(deadline,before+std::chrono::seconds(cfg.sat_seconds)),&result);
            double elapsed=std::chrono::duration<double>(Clock::now()-before).count();
            evaluation_seconds+=elapsed;route_seconds+=elapsed;
            std::cout<<"sat-result status="<<int(result.status)<<" seconds="<<elapsed<<" "<<result.detail<<std::endl;
            if (result.status==SatStatus::Sat &&
                accept(item.p,routes,&result.rows,"sat-"+std::to_string(item.trial)+"-"+std::to_string(item.variant),
                       seed+item.variant,item.cross,item.occupied,false)) {accepted=true;break;}
        }
        if (!accepted) {report_time();throw std::runtime_error("no top-K SAT candidate passed native gates");}
    }
    report_time();
}
}
