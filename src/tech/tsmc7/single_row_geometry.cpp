#include "tech/tsmc7/single_row_geometry.hpp"
#include "tech/tsmc7/native_contacts.hpp"

namespace stdgen::n7 {
// A routed port can expose multiple electrically connected stripes. Record
// their net while the single-row writer still knows which tree owns them.
struct PinGeometry : RowGeometry {
    void box(int layer,int mask,int a,int b,int c,int d) {
        RowGeometry::box(layer,mask,a,b,c,d);
        if (!owner.empty() && (layer==31 || layer==32))
            text(202,owner,(a+c)/2,(b+d)/2,layer);
    }
    void text(int layer,const std::string& name,int x,int y,int type) {
        if (std::none_of(labels.begin(),labels.end(),[&](const Label& l){
            return l.layer==layer && l.type==type && l.x==x && l.y==y && l.name==name;
        })) RowGeometry::text(layer,name,x,y,type);
    }
};
inline void routing_owner(PinGeometry& g,const std::string& net) {g.owner=net;}

std::optional<RowGeometry> single_row_geometry(const Cell& cell,const Placement& p,const std::vector<NetRoute>& routes) {
    PinGeometry g;
    draw(g,p,routes);
    std::string reason;
    if (!budget_od(g,p,reason) || !gate_domains_ok(g,p,routes) || !terminal_geometry_ok(g,routes)) return {};
    for (const auto& e:cpo_endpoints(g,p)) if (e.violated()) return {};
    return legalize_single_row_stems(g,cell,width(p),routes);
}
}
