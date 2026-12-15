#include "tech/tsmc7/diffusion_seams.hpp"
#include "tech/tsmc7/native_contacts.hpp"

namespace stdgen::n7 {
namespace {
struct Face {
    int x=0;
    const std::string* net=nullptr;
};
using Faces=std::array<Face,2>;

void nearest(Face& face,int x,const std::string& net,bool last) {
    if (!face.net || (last ? x>face.x : x<face.x)) face={x,&net};
}

bool fits(const Faces& tail,const Faces& head,int shift) {
    for (size_t side=0;side<tail.size();++side) {
        const auto& a=tail[side];
        const auto& b=head[side];
        if (!a.net || !b.net) continue;
        // Diffusion axes are measured in half-CPP. Coincident axes
        // can share one net. A break needs two vacant gate sites.
        int space=b.x+shift-a.x;
        if (space<4 && !(space==0 && *a.net==*b.net)) return false;
    }
    return true;
}
}

void append_block(Placement& prefix,const Placement& block,bool mirror,std::optional<int> gap) {
    int offset=prefix.width;
    if (gap) offset+=*gap;
    else {
        Faces tail{},head{};
        for (const auto* band:{&prefix.n,&prefix.p}) for (const auto& d:*band)
            nearest(tail[d.fet.pmos],d.x+2,d.flipped ? d.fet.drain:d.fet.source,true);
        for (const auto* band:{&block.n,&block.p}) for (const auto& d:*band) {
            int x=mirror ? block.width-2-d.x:d.x;
            nearest(head[d.fet.pmos],x,(mirror!=d.flipped) ? d.fet.source:d.fet.drain,false);
        }
        while (!fits(tail,head,offset)) offset+=2;
    }
    for (const auto* band:{&block.n,&block.p}) for (auto d:*band) {
        if (mirror) {d.x=block.width-2-d.x;d.flipped=!d.flipped;}
        d.x+=offset;
        (d.fet.pmos ? prefix.p:prefix.n).push_back(std::move(d));
    }
    prefix.width=offset+block.width;
}

std::vector<Placement> compact_diffusion_seams(const Placement& base,int rows,bool fixed_width) {
    std::vector<Placement> options;
    for (int r=0;r<rows;++r) {
        auto row=row_view(base,r);
        std::set<int> sites;
        int other_end=0;
        for (const auto* band:{&base.n,&base.p}) for (const auto& d:*band) {
            if (d.row==r) sites.insert(d.x);
            else other_end=std::max(other_end,d.x+2);
        }
        if (sites.empty()) continue;
        int previous=*sites.begin();
        for (int cut:sites) {
            int gap=cut-previous-2;
            previous=cut;
            if (gap<=0) continue;
            Faces tail{},head{};
            for (const auto* band:{&row.n,&row.p}) for (const auto& d:*band) {
                if (d.x<cut) nearest(tail[d.fet.pmos],d.x+2,d.flipped ? d.fet.drain:d.fet.source,true);
                else nearest(head[d.fet.pmos],d.x,d.flipped ? d.fet.source:d.fet.drain,false);
            }
            // Try zero, one and two retained sites. In a staggered row,
            // deleting one site can fail even when deleting both succeeds.
            for (int leave=0;leave<=4 && leave<gap;leave+=2) {
                int remove=gap-leave;
                if (!fits(tail,head,-remove)) continue;
                int width=fixed_width ? base.width : std::max(other_end,base.width-remove);
                Placement p{base.n,base.p,width}; // contact columns must be selected afresh
                p.packed_rows=base.packed_rows;
                if (base.reported_width>=0) p.reported_width=width+1;
                for (auto* band:{&p.n,&p.p}) for (auto& d:*band)
                    if (d.row==r && d.x>=cut) d.x-=remove;
                bool valid=true;
                for (int i=0;i<rows && valid;++i) {
                    auto slice=row_view(p,i);
                    RowGeometry drawn;
                    draw(drawn,slice,{});
                    std::string reason;
                    valid=budget_od(drawn,slice,reason) && supply_gates_connected(slice);
                }
                if (valid) {
                    p.compaction={r,cut,remove,n7::width(base)/pitch};
                    options.push_back(std::move(p));
                }
            }
        }
    }
    return options;
}
}
