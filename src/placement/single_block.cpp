#include "tech/tsmc7/layout.hpp"
#include "model_pool.hpp"
#include "tech/tsmc7/od_budget.hpp"
#include "search_log.hpp"
#include "placement/single_block.hpp"
#include "placement/single_row_orders.hpp"
#include "placement/placement_internal.hpp"
#include "placement/euler_block.hpp"
#include "tech/tsmc7/block_contacts.hpp"
#include "tech/tsmc7/grid.hpp"
#include <map>
#include <algorithm>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace stdgen::placement {
namespace {
using z3::expr;
using Ids = std::unordered_map<std::string,int>;

struct Vars {
    const Fet& fet;
    expr fins, length, drain, gate, source, x, flip, left, right, merge_left, merge_right;
    std::vector<expr> neighbors_left, neighbors_right;

    Vars(z3::optimize& opt, const Fet& f, const Ids& ids, int bound)
        : fet(f), fins(opt.ctx().int_val(f.fins)), length(opt.ctx().int_val(2)),
          drain(opt.ctx().int_val(ids.at(f.drain))), gate(opt.ctx().int_val(ids.at(f.gate))),
          source(opt.ctx().int_val(ids.at(f.source))), x(opt.ctx().int_const((f.name+"_x").c_str())),
          flip(opt.ctx()), left(opt.ctx()), right(opt.ctx()), merge_left(opt.ctx()), merge_right(opt.ctx()) {
        opt.add(x >= 0);
        opt.add(x <= bound);
        opt.add(x % 2 == 0);
        flip = opt.ctx().bool_const((f.name+"_flip").c_str());
        left = z3::ite(flip == opt.ctx().bool_val(false), drain, source);
        right = z3::ite(flip == opt.ctx().bool_val(false), source, drain);
        merge_left = opt.ctx().bool_const((f.name+"_o_l").c_str());
        merge_right = opt.ctx().bool_const((f.name+"_o_r").c_str());
    }
};

void pair_rpc(z3::optimize& opt, Vars& a, const Vars& b, const expr& allow_fin_step) {
    auto& c = opt.ctx();
    const auto name = a.fet.name + "_" + b.fet.name;
    const expr left = c.bool_const((name+"_o_l_amo").c_str());
    const expr right = c.bool_const((name+"_o_r_amo").c_str());
    a.neighbors_left.push_back(left);
    a.neighbors_right.push_back(right);

    // setRPC constructs six cases for an ordered pair. Explicit operator calls
    // preserve the reference GCC build's argument order. With tied optima,
    // changing the Z3 expression creation order can change which model is returned.
    const expr away_left = a.x > b.x+b.length && a.merge_left;
    const expr away_right = a.x+a.length < b.x && a.merge_right;
    const expr open_left = operator&&(a.x > b.x+b.length,!a.merge_left);
    const expr open_right = operator&&(a.x+a.length < b.x,!a.merge_right);
    const expr left_match = a.left == b.right;
    const expr right_match = a.right == b.left;
    const expr touch_left = operator&&(operator&&(a.x == b.x+b.length, a.left == b.right),
        operator||(allow_fin_step, operator&&(!allow_fin_step, a.fins == b.fins)));
    const expr touch_right = operator&&(operator&&(a.x+a.length == b.x, a.right == b.left),
        operator||(allow_fin_step, operator&&(!allow_fin_step, a.fins == b.fins)));
    const expr only_left = left && !right;
    const expr only_right = !left && right;
    const expr neither = operator&&(!left,!right);
    const expr gap_left = a.x >= b.x+b.length+2 && neither;
    const expr gap_right = a.x+a.length+2 <= b.x && neither;
    const expr open_left_gap = z3::ite(left_match,a.x>=b.x+b.length+2,a.x>=b.x+b.length+4) && neither;
    const expr open_right_gap = z3::ite(right_match,a.x+a.length+2<=b.x,a.x+a.length+4<=b.x) && neither;
    const expr join_left = a.x == b.x+b.length && only_left;
    const expr join_right = a.x+a.length == b.x && only_right;
    const expr rule = z3::ite(away_left, gap_left,
                      z3::ite(away_right, gap_right,
                      z3::ite(open_left, open_left_gap,
                      z3::ite(open_right, open_right_gap,
                      z3::ite(touch_left, join_left,
                      z3::ite(touch_right, join_right,c.bool_val(false)))))));
    opt.add(rule.simplify());
}

expr any_neighbor(z3::context& ctx, const std::vector<expr>& flags) {
    auto disjunction = ctx.bool_val(false);
    for (const auto& flag : flags) {
        const auto next = disjunction || flag;
        disjunction = next;
    }
    return disjunction.simplify();
}

void horizontal_length(z3::optimize& opt, const Cell& cell, const Ids& ids,
                       const std::vector<Vars>& vars, int bound, const std::vector<std::string>& wirelength_order) {
    auto& c = opt.ctx();
    auto horizontal = c.int_const("horizontal_wl"), total = c.int_val(0);
    std::set<std::string> ports(cell.pins.begin(),cell.pins.end());
    for (const auto& name : wirelength_order) {
        auto net = c.int_val(ids.at(name));
        if (name == "VDD" || name == "VSS" || ports.count(name)) continue;
        auto lo = c.int_const((name+"_lb").c_str());
        auto hi = c.int_const((name+"_rb").c_str());
        auto span = c.int_const((name+"nhwl").c_str());
        opt.add(lo >= 0);
        opt.add(hi <= bound);
        opt.add(lo <= hi);
        opt.add(span == hi-lo);
        for (const auto& d : vars) {
            if (d.fet.drain == name || d.fet.source == name) {
                // setWireLengthH constructs these expressions in order and
                // keeps all of them alive until the simplified guard is added.
                auto constrain_terminal = [&](const expr& terminal, bool right) {
                    const auto yes = c.bool_val(true);
                    const auto x = right ? d.x + d.length : d.x;
                    const auto upper = hi >= x;
                    const auto lower = lo <= x;
                    const auto inside = lower && upper;
                    const auto match = terminal == net;
                    const auto guarded = z3::ite(match, inside, yes);
                    opt.add(guarded.simplify());
                };
                constrain_terminal(d.left, false);
                constrain_terminal(d.right, true);
            }
            if (d.fet.gate == name) {
                const auto x = d.x + 1;
                const auto upper = hi >= x;
                const auto lower = lo <= x;
                opt.add(lower && upper);
            }
        }
        const auto next = total + span;
        total = next;
    }
    opt.add(horizontal == total);
    opt.minimize(horizontal);
}
// Learn a local geometric nogood only for mandatory, unstrapped diffusion
// pads. Preserve other alternatives (including MP) in the full check. A pad
// also needs a reason to route: a separate gate, a port, or another MD pad.
void exclude_dead_diffusions(z3::optimize& opt,const std::vector<Vars>& vars,const Ids& ids,
                             const Cell& cell,int bound,std::vector<n7::DiffusionGroup> groups,
                             std::chrono::steady_clock::time_point deadline) {
    std::set<std::string> strapped,required(cell.pins.begin(),cell.pins.end());
    for (const auto& f:cell.devices) {
        required.insert(f.gate);
        if (n7::local_short(f)) strapped.insert(f.gate);
    }
    groups.erase(std::remove_if(groups.begin(),groups.end(),[&](const auto& g) {
        if (strapped.count(g.net) || g.sites.size()!=2) return true;
        auto [c,t]=g.sites[0];
        return g.sites[1]!=std::make_pair(c,t==2 ? 4 : 6) || (t!=2 && t!=8);
    }),groups.end());
    if (n7::block_contacts_feasible(groups,deadline)) return;
    // Minimize the cut/MD witness, keeping coordinates in the block frame.
    auto all=groups;
    for (size_t i=0;i<groups.size();) {
        auto subset=groups;
        subset.erase(subset.begin()+i);
        if (n7::block_contacts_feasible(subset,deadline)) ++i;
        else groups=std::move(subset);
    }
    std::map<std::string,int> count;
    for (const auto& g:groups) ++count[g.net];
    for (const auto& [net,n]:count) if (n==1 && !required.count(net)) {
        auto sole=std::find_if(groups.begin(),groups.end(),[&](const auto& g){return g.net==net;});
        auto other=std::find_if(all.begin(),all.end(),[&](const auto& g){return g.net==net && g.sites!=sole->sites;});
        if (other==all.end()) return;
        groups.push_back(*other);
    }
    auto& ctx=opt.ctx();
    std::map<std::tuple<bool,int,std::string>,expr> has_pad;
    auto occupies=[&](bool upper,int col,const std::string& net) {
        auto key=std::make_tuple(upper,col,net);
        auto found=has_pad.find(key);
        if (found!=has_pad.end()) return found->second;
        z3::expr_vector choices(ctx);
        for (const auto& a:vars) if (a.fet.pmos==upper && (a.fet.source==net || a.fet.drain==net)) {
            choices.push_back(a.x==col && a.left==ids.at(net));
            choices.push_back(a.x+2==col && a.right==ids.at(net));
        }
        return has_pad.emplace(key,z3::mk_or(choices)).first->second;
    };
    int first=groups.front().sites[0].first,last=first;
    for (const auto& g:groups) {
        first=std::min(first,g.sites[0].first);
        last=std::max(last,g.sites[0].first);
    }
    for (int offset=0;offset+last-first<=bound+2;offset+=2) for (bool mirror:{false,true}) {
        z3::expr_vector match(ctx);
        for (const auto& g:groups) {
            auto [c,t]=g.sites.front();
            match.push_back(occupies(t==8,offset+(mirror ? last-c : c-first),g.net));
        }
        opt.add(!z3::mk_and(match));
    }
    std::cout<<"local MD/CM0 learned pads="<<groups.size()<<" span_columns="<<last-first<<std::endl;
}

}

Placement solve_single_block(const Cell& cell, const Cell* whole_cell, const PlacementFeedback* feedback, bool enumerate, bool check_block_contacts,size_t block_index,Placement* compact_order) {
    if (cell.devices.empty()) throw std::runtime_error("no devices in "+cell.name);
    z3::context c;
    z3::optimize opt(c);
    auto width = c.int_const("cell_width");
    const auto allow_fin_step = c.bool_val(true);
    const Cell& netlist = whole_cell ? *whole_cell : cell;
    const auto wirelength_order = net_order(netlist);
    Ids ids;
    for (const auto& net : wirelength_order) ids.emplace(net,static_cast<int>(ids.size()));
    const int n = std::count_if(cell.devices.begin(),cell.devices.end(),[](const Fet& f){return !f.pmos;});
    const int bound = std::max(n,static_cast<int>(cell.devices.size())-n)*6-3;
    std::vector<Vars> vars;
    vars.reserve(cell.devices.size());
    for (bool p : {false,true})
        for (const auto& f : cell.devices) if (f.pmos == p) vars.emplace_back(opt,f,ids,bound);
    for (auto& a : vars)
        for (const auto& b : vars)
            if (&a != &b && a.fet.pmos == b.fet.pmos) pair_rpc(opt,a,b,allow_fin_step);
    for (const auto& a : vars) {
        auto connect = [&](const expr& side, std::vector<expr> neighbors) {
            opt.add(side == any_neighbor(c,neighbors));
        };
        connect(a.merge_left,a.neighbors_left);
        connect(a.merge_right,a.neighbors_right);
    }
    opt.add(width >= 0);
    for (const auto& a : vars) opt.add(width >= a.x+a.length);
    opt.minimize(width);
    for (const auto& a : vars) if (!a.fet.pmos)
        for (const auto& b : vars) if (b.fet.pmos) {
            const auto gate_rule = z3::ite(a.x == b.x,a.gate == b.gate,c.bool_val(true));
            opt.add(gate_rule.simplify());
        }
    horizontal_length(opt,netlist,ids,vars,bound,wirelength_order);
    remaining(opt,feedback);
    z3::expr_vector decisions(c);
    for (const auto& a:vars) { decisions.push_back(a.x); decisions.push_back(a.flip); }
    auto read=[&](const z3::model& model) {
        Placement result{{},{},model.eval(width).get_numeral_int()};
        for (const auto& a : vars) {
            auto& row = a.fet.pmos ? result.p : result.n;
            row.push_back({a.fet,model.eval(a.x).get_numeral_int(),model.eval(a.flip).is_true()});
        }
        for (auto* row : {&result.n,&result.p})
            std::sort(row->begin(),row->end(),[](const Placed& a,const Placed& b){return a.x<b.x;});
        // 1R routes device orders and can open a PODE break before locking
        // the shape. Feed the regenerated shape through the same admission.
        if (!check_block_contacts) {
            if (compact_order) *compact_order=result;
            separate_pode_ends(result);
        }
        return result;
    };
    unsigned shape=0;
    std::vector<n7::DiffusionGroup> contacts;
    const auto deadline=feedback ? feedback->deadline : Config::Clock::time_point::max();
    PlacementFeedback local{deadline,[&](const Placement& p) {
        ++shape;
        contacts.clear();
        std::string reason;
        if (!n7::local_od_ok(p,reason)) {
            search_log("enclosed-od rejected source=smt block=",block_index," shape=",shape,
                       " intended_columns=",p.width," printed_cpp=",n7::width(p)/n7::pitch," ",reason);
            return false;
        }
        if (check_block_contacts) {
            contacts=n7::block_diffusions(netlist,p);
            if (!n7::block_contacts_feasible(contacts,deadline)) {
                search_log("local MD/CM0 rejected block=",block_index," shape=",shape,
                           " diffusion_groups=",contacts.size()," columns=",p.width);
                return false;
            }
        }
        return !enumerate || !feedback || !feedback->try_route || feedback->try_route(p);
    }};
    if (feedback) local.cancelled=feedback->cancelled;
    return solve_pool(opt,decisions,&local,read,[&](const Placement&) {
        if (!contacts.empty()) exclude_dead_diffusions(opt,vars,ids,netlist,bound,contacts,feedback->deadline);
    });
}
std::vector<Placement> local_candidates(const Cell& part,const Cell& whole,const Config& config,
                                        const PlacementFeedback* feedback,size_t block_index,Placement* compact_order) {

    using Clock=std::chrono::steady_clock;
    const auto now=Clock::now();
    if (feedback && (now>=feedback->deadline || (feedback->cancelled && feedback->cancelled()))) return {};
    auto end=now+std::chrono::seconds(60);
    if (feedback) end=std::min(end,now+(feedback->deadline-now)/4);
    const size_t p=std::count_if(part.devices.begin(),part.devices.end(),[](const Fet& f){return f.pmos;});
    // A fully paired Euler trail attains both the gate-count width bound
    // and complete N/P gate sharing. For a large sub-block in the one-row
    // order portfolio this supplies an immediate compact order. Keep the
    // regular solver for incomplete trails, split gates and direct routing.
    if (compact_order && config.rows==1 && &part!=&whole && 2*p==part.devices.size() && p>4) {
        auto paths=euler_candidates(part,whole,std::min(end,now+std::chrono::seconds(1)),block_index,feedback);
        if (!paths.empty()) {
            const auto& shape=paths.front();
            if (shape.width==2*int(p) &&
                std::equal(shape.n.begin(),shape.n.end(),shape.p.begin(),[](const auto& n,const auto& h) {
                    return n.x==h.x && n.fet.gate==h.fet.gate;
                })) {
                *compact_order=shape;
                search_log("single-row Euler block=",block_index," fully_paired_sites=",p);
                return paths;
            }
        }
    }
    if (config.rows>1 && std::max(p,part.devices.size()-p)>4) {
        const auto dfs_end=now+(end-now)/2;
        auto candidates=euler_candidates(part,whole,dfs_end,block_index,feedback);
        if (!candidates.empty()) return candidates;
    }
    PlacementFeedback bounded{end,{}};
    if (feedback) bounded.cancelled=feedback->cancelled;
    Placement primary{};
    try {
        const bool route_local=config.rows==1 && &part==&whole && feedback && feedback->try_route;
        if (route_local) bounded.try_route=feedback->try_route;
        primary=solve_single_block(part,&whole,&bounded,route_local,config.rows>1,block_index,compact_order);
    } catch (const PoolExhausted& error) {
        search_log("local solve yielded block=",block_index," rows=",config.rows," reason=",error.what());
        if (compact_order) *compact_order={};
        if (config.rows==1) {
            auto next=Clock::now();
            auto until=std::min(next+std::chrono::seconds(60),
                                feedback ? next+(feedback->deadline-next)/4 : Clock::time_point::max());
            auto paths=euler_candidates(part,whole,until,block_index,feedback);
            if (&part==&whole && feedback && feedback->try_route) {
                for (const auto& path:paths) if (feedback->try_route(path)) return {path};
                return {};
            }
            return paths;
        }
        return {};
    } catch (const n7::ContactCheckInconclusive& error) {
        search_log("local contacts yielded block=",block_index," reason=",error.what());
        return {};
    }
    std::vector<Placement> choices{primary};
    if (config.rows>1 && feedback && config.global_placer=="sa" && !config.negotiated_routing && part.devices.size()>2 && std::max(p,part.devices.size()-p)<=4) {
        // SA can change an internal diffusion order only if the local archive
        // exposes it. Keep the solver optimum along with distinct Euler faces.
        auto paths=euler_candidates(part,whole,end,block_index,feedback);
        const auto nf=n7::stripe(primary.n), pf=n7::stripe(primary.p);
        for (auto& path:paths) {
            if (n7::stripe(path.n)==nf && n7::stripe(path.p)==pf) continue;
            choices.push_back(std::move(path));
        }
    }
    return choices;
}
}
