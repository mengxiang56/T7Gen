#include "placement/row_compaction.hpp"
#include "search_log.hpp"
#include "model_pool.hpp"
#include "tech/tsmc7/block_order.hpp"
#include "tech/tsmc7/islands.hpp"
#include "tech/tsmc7/paired_rows.hpp"
#include "placement/placement_internal.hpp"
#include "placement/single_block.hpp"
#include "placement/producer_schedule.hpp"
#include "placement/partition_tiles.hpp"
#include "placement/h240_blocks.hpp"
#include "placement/sa_global.hpp"
#include "placement/row_trails.hpp"
#include "placement/row_assignment.hpp"
#include "placement/single_row_orders.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <optional>
#include <random>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace stdgen {
namespace {
using placement::is_supply;

bool cancelled(const PlacementFeedback* feedback) {
    return feedback && feedback->cancelled && feedback->cancelled();
}

// Partition a single row by transistor drain/source connectivity.
std::vector<std::vector<size_t>> single_row_components(const Cell& cell) {
    std::map<std::string, std::vector<size_t>> incident;
    for (size_t i = 0; i < cell.devices.size(); ++i) {
        const auto& device = cell.devices[i];
        for (const auto* net : {&device.drain, &device.source})
            if (!is_supply(*net)) incident[*net].push_back(i);
    }
    std::vector<bool> seen(cell.devices.size());
    std::vector<std::vector<size_t>> groups;
    for (size_t i = 0; i < cell.devices.size(); ++i) {
        if (seen[i]) continue;
        auto& group = groups.emplace_back();
        group.push_back(i);
        seen[i] = true;
        for (size_t head = 0; head < group.size(); ++head) {
            const auto& d = cell.devices[group[head]];
            for (const auto* net : {&d.drain, &d.source}) {
                auto it = incident.find(*net);
                if (it == incident.end()) continue;
                for (auto neighbor : it->second) {
                    if (seen[neighbor]) continue;
                    seen[neighbor] = true;
                    group.push_back(neighbor);
                }
                incident.erase(it);  // All devices at this net are now in the queue.
            }
        }
    }
    return groups;
}

// Place one electrical block in local coordinates, retaining its index for feedback.
std::vector<Placement> partial_placement(const Cell& cell, const std::vector<size_t>& group,const Config& config,const PlacementFeedback* feedback,size_t index,Placement* compact_order) {
    Cell part{cell.name, cell.pins, {}};
    for (auto i : group) {
        const auto& fet = cell.devices[i];
        part.devices.push_back(fet);
    }
    return placement::local_candidates(part,cell,config,feedback,index,compact_order);
}

using BlockOrder=std::vector<std::vector<size_t>>;
struct OrderSearch {
    // Patterns stored in the canonical horizontal orientation for this row assignment.
    std::map<BlockOrder,std::vector<std::vector<bool>>> flips;
    std::set<placement::PackingKey> submitted;
    std::set<placement::PackingKey> compact_submitted;
    unsigned visits=0;
    bool exhausted=false;
};

// Visit row assignments in ranked batches. The visitor receives one row per block,
// its order quota and retry state, and returns true when a placement is accepted.
void assign_rows(const Cell& cell, const std::vector<std::vector<size_t>>& groups,
                 const std::vector<Placement>& blocks, int nrows, const Config& config,
                 const PlacementFeedback* feedback,
                 const std::function<bool(const std::vector<int>&,unsigned,OrderSearch&,bool)>& visit) {
    if (cancelled(feedback)) return;
    OrderSearch single_pass;
    if (nrows==1) { visit(std::vector<int>(groups.size()),10,single_pass,true); return; }
    if (nrows>=3) {
        auto ranked=placement::ranked_row_assignments(blocks,nrows,feedback);
        std::vector<OrderSearch> histories(ranked.size());
        for (unsigned quota:{4u,10u}) {
            for (size_t i=0;i<ranked.size();++i) {
                if (cancelled(feedback) || (feedback && std::chrono::steady_clock::now()>=feedback->deadline)) return;
                if (histories[i].exhausted) continue;
                search_log("row-search assignment=",i+1," ranked=",ranked.size()," quota=",quota);
                if (visit(ranked[i],quota,histories[i],i+1==ranked.size())) return;
            }
            if (!feedback) break;
        }
        return;
    }
    const bool enumerate=feedback!=nullptr;
    const int fixed_width_nm=config.fixed_width_nm;
    const bool band_packing=enumerate && fixed_width_nm && config.global_placer=="sa";
    if (band_packing) {
        // Across all rows every diffusion trail needs two PODE sites.
        // A row boundary consumes the same two sites as an internal
        // break. This lower bound survives all SA row migrations.
        const int minimum=n7::diffusion_lower_bound(cell)/n7::pitch;
        if (minimum>nrows*(fixed_width_nm/57)) {
            search_log("no feasible whole-block row assignment diffusion_min_row_cpp=",minimum);
            return;
        }
    }
    z3::context c;
    z3::optimize opt(c);
    auto row_var = [&](const std::string& name) {
        auto expr = c.int_const(name.c_str());
        opt.add(expr>=0 && expr<nrows);
        return expr;
    };
    std::array<std::vector<std::pair<const Fet*,z3::expr>>,2> devices;
    std::vector<size_t> group_of(cell.devices.size());
    for (size_t i=0;i<groups.size();++i)
        for (auto d : groups[i]) group_of[d]=i;
    // The cluster solver has an integer row for every N/P device and one per cluster.
    std::vector<z3::expr> row;
    for (int p=0;p<2;++p) {
        for (const auto& d : cell.devices) {
            if (d.pmos!=p) continue;
            std::string name=(p?"pmos_row_":"nmos_row_")+std::to_string(devices[p].size());
            devices[p].emplace_back(&d,row_var(name));
        }
    }
    for (size_t i=0;i<groups.size();++i) row.push_back(row_var("cpm_"+std::to_string(i)));
    for (const auto& side : devices)
        for (const auto& [device,r] : side) opt.add(r==row[group_of[device-cell.devices.data()]]);
    const auto nets=placement::net_order(cell);
    using RowValues=std::array<std::vector<z3::expr>,2>;
    std::vector<RowValues> counts(nrows);
    for (const auto& name : nets)
        for (int r=0;r<nrows;++r) for (int p=0;p<2;++p)
            counts[r][p].push_back(c.int_const((name+std::to_string(r)+(p?"p":"n")).c_str()));
    const auto zero = c.int_val(0), one = c.int_val(1);
    for (size_t k=0;k<nets.size();++k) {
        const auto& name=nets[k];
        for (int r=0;r<nrows;++r) {
            std::array<z3::expr,2> total{zero,zero};
            for (int p=0;p<2;++p) {
                for (const auto& [d,assigned]:devices[p]) {
                    int degree=(d->drain==name)+(d->source==name);
                    total[p]=total[p]+z3::ite(assigned==r,c.int_val(degree),zero);
                }
            }
            for (int p=0;p<2;++p) opt.add(counts[r][p][k]==total[p]);
        }
    }
    RowValues loads, widths, breaks;
    for (int r=0;r<nrows;++r) for (int p=0;p<2;++p) {
        auto load=zero;
        for (const auto& entry:devices[p]) load=load+z3::ite(entry.second==r,one,zero);
        opt.add(load<=static_cast<int>(devices[p].size())/nrows+3);
        loads[p].push_back(load);
    }
    for (int r=0;r<nrows;++r) {
        if (feedback) opt.add(loads[0][r]+loads[1][r]>=1);
        for (int p=0;p<2;++p)
            widths[p].push_back(c.int_const(((p?"pmos_width_":"nmos_width_")+std::to_string(r)).c_str()));
        for (int p=0;p<2;++p) opt.add(widths[p][r]>=0);
    }
    for (int r=0;r<nrows;++r) for (int p=0;p<2;++p) opt.add(widths[p][r]==loads[p][r]);
    for (int r=0;r<nrows;++r) {
        for (int p=0;p<2;++p)
            breaks[p].push_back(c.int_const(((p?"pmos_breaks_":"nmos_breaks_")+std::to_string(r)).c_str()));
        for (int p=0;p<2;++p) opt.add(breaks[p][r]>=0);
        std::array<z3::expr,2> odd{zero,zero};
        for (size_t k=0;k<nets.size();++k) for (int p=0;p<2;++p)
            odd[p]=odd[p]+z3::ite(counts[r][p][k]%2==1,one,zero);
        for (int p=0;p<2;++p) opt.add(breaks[p][r]==z3::ite(odd[p]>2,odd[p]-2,zero));
    }
    std::vector<z3::expr> estimates;
    for (int r=0;r<nrows;++r) {
        // The native row solver exposes a configurable break weight, called with 1.
        auto n=widths[0][r]+breaks[0][r]*1, p=widths[1][r]+breaks[1][r]*1;
        estimates.push_back(z3::ite(n>p,n,p));
    }
    auto peak=c.int_const("cell_width");
    opt.add(peak>=0);
    for (const auto& widest : estimates) {
        opt.add(widest<=static_cast<int>(cell.devices.size()*2)/nrows);
        opt.add(peak>=widest);
    }
    opt.minimize(peak);
    auto terminal_cost=zero;
    if (enumerate) {
        terminal_cost=placement::crossing_terminals(cell,group_of,row,nrows);
        opt.minimize(terminal_cost);
        // Keep the sum of block widths as a packing estimate. SA can
        // interleave the two bands of different blocks, so only the
        // occupied gate count per polarity is a necessary capacity bound.
        // The rigid Z3 packer still requires disjoint block interiors.
        for (int r=0;r<nrows;++r) {
            auto extent=zero;
            for (size_t b=0;b<blocks.size();++b)
                extent=extent+z3::ite(row[b]==r,c.int_val(blocks[b].width),zero);
            opt.add(2*peak>=extent);
            if (fixed_width_nm) {
                const int sites=fixed_width_nm/57-2;
                if (band_packing) {
                    for (int p:{0,1}) opt.add(loads[p][r]<=sites);
                } else opt.add(extent<=2*sites);
            }
        }
    }
    auto vertical=c.int_const("vertical_wl");
    auto wire_sum=zero;
    for (const auto& name:nets) {
        auto lo=c.int_const((name+"_lb").c_str()), hi=c.int_const((name+"_ub").c_str());
        auto length=c.int_const((name+"nvwl").c_str());
        opt.add(lo>=0); opt.add(hi<nrows); opt.add(lo<=hi); opt.add(length==hi-lo);
        for (size_t i=0;i<cell.devices.size();++i) {
            const auto& d=cell.devices[i];
            // Includes body contacts and supplies. A gate occurrence alone does
            // not extend the vertical envelope in RowPartitioning::partition_cluster.
            for (const auto* pin:{&d.drain,&d.source,&d.bulk}) if (*pin==name) {
                opt.add(lo<=row[group_of[i]]);
                opt.add(hi>=row[group_of[i]]);
            }
        }
        wire_sum=wire_sum+length;
    }
    vertical=wire_sum;
    opt.minimize(vertical);
    if (enumerate && nrows==2) {
        // A block's local solver fixes its transistor order. Preserve its
        // D/G/S coordinates and both diffusion edge signatures when scoring
        // provisional row orders. Coordinates here are half-CPP columns.
        struct Profile {
            std::map<int,std::pair<int,int>> spans;
            std::array<std::array<std::string,2>,2> ends;
        };
        std::map<std::string,int> signal_ids;
        std::vector<Profile> profiles(blocks.size());
        for (size_t i=0;i<blocks.size();++i) {
            for (int side=0;side<2;++side) for (const auto& d:side ? blocks[i].p : blocks[i].n) {
                const std::array<std::string,3> pins{d.flipped ? d.fet.source : d.fet.drain,
                    d.fet.gate,d.flipped ? d.fet.drain : d.fet.source};
                for (int k=0;k<3;++k) {
                    const int x=d.x+k;
                    const auto& name=pins[k];
                    if (x==0) profiles[i].ends[0][side]=name;
                    if (x==blocks[i].width) profiles[i].ends[1][side]=name;
                    if (is_supply(name) || name=="VPP" || name=="VBB") continue;
                    int id=signal_ids.emplace(name,signal_ids.size()).first->second;
                    auto& span=profiles[i].spans.emplace(id,std::make_pair(x,x)).first->second;
                    span.first=std::min(span.first,x);
                    span.second=std::max(span.second,x);
                }
            }
        }
        // Rank within the fixed width first. Overflow is an estimate, never
        // a rejection. The actual spacing and OD models still decide legality.
        struct Demand {int width,peak,run,total;};
        auto key=[](Demand d){return std::make_tuple(d.width,d.peak,d.run,d.total);};
        auto estimate=[&](const std::vector<int>& order,const std::vector<int>& flips) {
            int x=0;
            std::vector<std::pair<int,int>> span(signal_ids.size(),{0,-1});
            for (size_t j=0;j<order.size();++j) {
                int b=order[j],f=flips[j],w=blocks[b].width;
                if (j && profiles[order[j-1]].ends[1-flips[j-1]]!=profiles[b].ends[f])
                    x+=4; // unmatched end faces: reserve two sites in the rough packing
                for (auto [id,local]:profiles[b].spans) {
                    int left=x+(f ? w-local.second : local.first);
                    int right=x+(f ? w-local.first : local.second);
                    auto& net=span[id];
                    if (net.second<0) net={left,right};
                    else net={std::min(net.first,left),std::max(net.second,right)};
                }
                x+=w;
            }
            std::vector<int> delta(x/2+2);
            for (auto [lo,hi]:span) {
                // Strictly straddle the site cut. Each signal counts once.
                int first=lo/2+1,stop=(hi+1)/2;
                if (first<stop) {++delta[first];--delta[stop];}
            }
            Demand d{x,0,0,0};
            int active=0,run=0;
            for (int change:delta) {
                active+=change;
                run=active>=4 ? run+1 : 0; // four horizontal signal tracks per H240 row
                d.peak=std::max(d.peak,active);
                d.run=std::max(d.run,run);
                d.total+=active;
            }
            return d;
        };
        std::map<std::vector<int>,Demand> cached;
        auto row_score=[&](std::vector<int> members) {
            auto found=cached.find(members);
            if (found!=cached.end()) return found->second;
            std::vector<int> order=members,flips(order.size(),0);
            Demand best=estimate(order,flips);
            auto sample=[&] {
                auto score=estimate(order,flips);
                if (key(score)<key(best)) best=score;
            };
            if (order.size()<=5) {
                do {
                    for (unsigned mask=0;mask<(1u<<order.size());++mask) {
                        for (size_t i=0;i<order.size();++i) flips[i]=(mask>>i)&1;
                        sample();
                    }
                } while (std::next_permutation(order.begin(),order.end()));
            } else {
                // Bound rough-placement cost for larger rows; equal subsets
                // see the same sample irrespective of the physical row index.
                std::mt19937 rng(1);
                for (int i=0;i<1024;++i) {
                    std::shuffle(order.begin(),order.end(),rng);
                    for (int& f:flips) f=rng()&1;
                    sample();
                }
            }
            cached.emplace(std::move(members),best);
            return best;
        };

        z3::solver feasible(c);
        feasible.add(opt.assertions());
        feasible.add(row.front()==0); // one representative of each row exchange
        using Score=std::array<int,8>;
        struct Candidate {Score score;std::vector<int> rows;};
        unsigned visited=0;
        bool exhausted=false;
        while (!exhausted) {
            // Small libraries of blocks get a complete ranking. For larger
            // spaces, visit bounded batches before requesting further models.
            std::vector<Candidate> batch;
            while (batch.size()<128) {
                if (cancelled(feedback)) return;
                auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(
                    feedback->deadline-std::chrono::steady_clock::now()).count();
                if (ms<=0) return;
                if (feedback->deadline!=std::chrono::steady_clock::time_point::max())
                    feasible.set("timeout",static_cast<unsigned>(ms));
                auto status=feasible.check();
                if (status==z3::unsat) {exhausted=true;break;}
                if (status!=z3::sat) throw placement::PoolExhausted("row-assignment solver unknown/timeout");
                auto model=feasible.get_model();
                std::vector<int> assignment;
                std::array<std::vector<int>,2> members;
                z3::expr_vector different(c);
                for (size_t i=0;i<row.size();++i) {
                    int r=model.eval(row[i]).get_numeral_int();
                    assignment.push_back(r);
                    members[r].push_back(i);
                    different.push_back(row[i]!=r);
                }
                feasible.add(z3::mk_or(different));
                auto a=row_score(members[0]),b=row_score(members[1]);
                // The row parity estimates are in CPP. Include both them and
                // the sampled block spacings in the half-CPP width ranking.
                int width=std::max({a.width,b.width,2*model.eval(estimates[0]).get_numeral_int(),
                                    2*model.eval(estimates[1]).get_numeral_int()});
                int overflow=fixed_width_nm ? std::max(0,width-2*(fixed_width_nm/57-2)) : 0;
                Score score{overflow,width,std::max(a.peak,b.peak),
                    std::max(a.run,b.run),a.peak+b.peak,a.run+b.run,a.total+b.total,
                    model.eval(terminal_cost).get_numeral_int()};
                batch.push_back({score,std::move(assignment)});
            }
            std::sort(batch.begin(),batch.end(),[](const Candidate& a,const Candidate& b) {
                return std::tie(a.score,a.rows)<std::tie(b.score,b.rows);
            });
            for (size_t i=0;i<batch.size();++i) {
                const auto& v=batch[i];
                std::ostringstream line;
                line<<"row-rank rank="<<visited+i+1<<" overflow_columns="<<v.score[0]
                    <<" max_row_columns="<<v.score[1]<<" cut_peak="<<v.score[2]<<" high_run_sites="<<v.score[3]
                    <<" sum_peaks="<<v.score[4]<<" sum_runs="<<v.score[5]<<" cut_total="<<v.score[6]
                    <<" crossing_terminals="<<v.score[7]<<" rows=";
                for (size_t j=0;j<v.rows.size();++j) line<<(j?",":"")<<v.rows[j];
                search_log(line.str());
            }
            // Breadth first over a ranked cohort; deepen the same partition
            // only after every member has had a chance to route two orders.
            constexpr size_t cohort_size=20;
            for (size_t first=0;first<batch.size();first+=cohort_size) {
                size_t end=std::min(first+cohort_size,batch.size());
                std::vector<OrderSearch> history(end-first);
                for (unsigned quota:{2u,10u}) {
                    for (size_t i=first;i<end;++i) {
                        if (cancelled(feedback)) return;
                        auto& search=history[i-first];
                        if (search.exhausted) continue;
                        const auto& v=batch[i];
                        std::ostringstream line;
                        line<<"row-search assignment="<<visited+i+1<<" round="<<(quota==2 ? 1:2)
                            <<" quota="<<quota<<" previous_orders="<<(search.flips.size()+search.submitted.size()+search.compact_submitted.size())
                            <<" crossing_terminals="<<v.score[7]<<" rows=";
                        for (size_t j=0;j<v.rows.size();++j) line<<(j?",":"")<<v.rows[j];
                        search_log(line.str());
                        if (visit(v.rows,quota,search,i+1==end)) return;
                    }
                }
            }
            visited+=batch.size();
        }
        if (!visited) search_log("no feasible whole-block row assignment");
        return;
    }
    placement::remaining(opt,feedback);
    const auto status=opt.check();
    if (status!=z3::sat) throw std::runtime_error(status==z3::unsat ?
        "row-assignment constraints are infeasible" : "row-assignment solver unknown/timeout");
    const auto model=opt.get_model();
    std::vector<int> result;
    for (const auto& r:row) result.push_back(model.eval(r).get_numeral_int());
    visit(result,10,single_pass,true);
}

struct BlockVar {
    z3::expr x, flip, merge_left, merge_right, extent;
    std::array<z3::expr,2> left, right;
    int width, row;
};

void block_spacing(z3::optimize& opt, const std::vector<BlockVar>& vars) {
    auto& ctx = opt.ctx();
    std::vector<std::vector<z3::expr>> left(vars.size()), right(vars.size());
    for (size_t i = 0; i < vars.size(); ++i) {
        const auto& a = vars[i];
        for (size_t j = 0; j < vars.size(); ++j) {
            if (i == j || a.row != vars[j].row) continue;
            const auto& b = vars[j];
            std::string prefix = std::to_string(i) + "_" + std::to_string(j);
            auto merge_l = ctx.bool_const((prefix + "_o_l_amo").c_str());
            auto merge_r = ctx.bool_const((prefix + "_o_r_amo").c_str());
            left[i].push_back(merge_l);
            right[i].push_back(merge_r);
            const auto past_left = a.x > b.x + b.extent && a.merge_left;
            const auto past_right = a.x + a.extent < b.x && a.merge_right;
            const auto past_unmerged_left = operator&&(a.x > b.x + b.extent, !a.merge_left);
            const auto past_unmerged_right = operator&&(a.x + a.extent < b.x, !a.merge_right);
            auto matches = [&](const auto& lhs, const auto& rhs) {
                auto both = ctx.bool_val(true);
                for (size_t side=0; side<lhs.size(); ++side) {
                    const auto next = both && lhs[side] == rhs[side];
                    both = next;
                }
                return both;
            };
            const auto left_match = matches(a.left,b.right);
            const auto right_match = matches(a.right,b.left);
            const auto join_left = a.x == b.x + b.extent && left_match;
            const auto join_right = a.x + a.extent == b.x && right_match;
            const auto left_only = merge_l && !merge_r;
            const auto right_only = !merge_l && merge_r;
            const auto neither = operator&&(!merge_l,!merge_r);
            const auto close_left = a.x >= b.x + b.extent + 2 && neither;
            const auto close_right = a.x + a.extent + 2 <= b.x && neither;
            const auto open_left = a.x >= b.x + b.extent + 4 && neither;
            const auto open_right = a.x + a.extent + 4 <= b.x && neither;
            const auto abut_left = a.x == b.x + b.extent && left_only;
            const auto abut_right = a.x + a.extent == b.x && right_only;
            // setRPC tests separation and then diffusion equality across both
            // polarities. Keep its construction order for Z3's tied models.
            const auto rule = z3::ite(past_left,close_left,
                              z3::ite(past_right,close_right,
                              z3::ite(past_unmerged_left,open_left,
                              z3::ite(past_unmerged_right,open_right,
                              z3::ite(join_left,abut_left,
                              z3::ite(join_right,abut_right,ctx.bool_val(false)))))));
            opt.add(rule.simplify());
        }
    }
    for (size_t i = 0; i < vars.size(); ++i) {
        // A row occupied by a single block has both merge flags true in the original model.
        auto any = [&](const std::vector<z3::expr>& adjacent) {
            if (adjacent.empty()) return ctx.bool_val(true);
            auto result = ctx.bool_val(false);
            for (const auto& flag : adjacent) {
                const auto next = result || flag;
                result = next;
            }
            return result.simplify();
        };
        opt.add(vars[i].merge_left == any(left[i]));
        opt.add(vars[i].merge_right == any(right[i]));
    }
}

// Per-band necessary bounds. The printed row resolves filler obstructions.
void constrain_h240_od_edges(z3::optimize& opt,const std::vector<Placement>& blocks,
                             const std::vector<BlockVar>& vars,int nrows,const z3::expr& columns) {
    auto& ctx=opt.ctx();
    for (int row=0;row<nrows;++row) {
        // Mirror row_offsets(): a single whole-site translation for both
        // polarities and both edges. The original x's still drive HPWL.
        const auto shift=2*ctx.int_const(("od_shift_sites_"+std::to_string(row)).c_str());
        std::array<z3::expr,2> first{columns+6,columns+6};
        std::array<z3::expr,2> last{ctx.int_val(-1),ctx.int_val(-1)};
        for (size_t i=0;i<vars.size();++i) {
            const auto& v=vars[i];
            if (v.row!=row) continue;
            for (int p=0;p<2;++p) {
                const auto& band=p ? blocks[i].p : blocks[i].n;
                if (band.empty()) continue;
                int lo=v.width, hi=0;
                for (const auto& device:band) {
                    lo=std::min(lo,device.x);
                    hi=std::max(hi,device.x+2);
                }
                const auto left=v.x+shift+z3::ite(v.flip,ctx.int_val(v.width-hi),ctx.int_val(lo));
                const auto right=v.x+shift+z3::ite(v.flip,ctx.int_val(v.width-lo),ctx.int_val(hi));
                opt.add(left>=0 && right<=columns);
                first[p]=z3::ite(left<first[p],left,first[p]);
                last[p]=z3::ite(right>last[p],right,last[p]);
            }
        }
        for (int p:{0,1}) {
            opt.add(first[p]!=4 && (last[p]<0 || columns-last[p]!=4));
            opt.add(n7::right_fill_reachable(last[p],last[1-p],columns));
        }
    }
}

// Combine local block layouts for this row assignment. Return the accepted cell
// placement, or an empty result so the row solver can continue enumeration.
std::optional<Placement> global_placement(const Cell& cell, const std::vector<Placement>& blocks,
                           const std::vector<int>& rows,
                           int nrows,const PlacementFeedback* feedback,const Config& config,
                           unsigned order_limit,OrderSearch& search,Placement* stitched) {
    if (cancelled(feedback)) return std::nullopt;
    if ((!feedback || !feedback->try_route) && config.rows==1 && !config.fixed_width_nm) {
        auto clustered=blocks;
        // Keep each subset DP bounded for large single-row fused netlists.
        while (clustered.size()>14) {
            std::vector<Placement> next;
            for (size_t i=0;i<clustered.size();i+=8) {
                auto end=clustered.begin()+std::min(i+8,clustered.size());
                next.push_back(n7::order_blocks({clustered.begin()+i,end}));
            }
            clustered=std::move(next);
        }
        auto result=n7::order_blocks(clustered,stitched);
        search_log("H240 subset placement: ",blocks.size()," blocks, ",n7::width(result)/2," nm");
        return result;
    }
    z3::context ctx;
    z3::optimize opt(ctx);
    const int max_x = static_cast<int>(cell.devices.size()*3 / nrows) + 6;
    const auto ordered_nets = placement::net_order(cell);
    std::unordered_map<std::string,int> net_ids;
    for (const auto& net : ordered_nets) net_ids.emplace(net,static_cast<int>(net_ids.size()));
    net_ids.emplace("",-1);
    const auto width = ctx.int_const("cell_width");
    std::vector<BlockVar> vars;
    std::map<std::string, std::vector<std::pair<size_t,int>>> locations;
    for (size_t i = 0; i < blocks.size(); ++i) {
        const auto& local = blocks[i];
        std::string name = std::to_string(i);
        std::array<std::vector<std::string>,2> stripes;
        for (int p=0; p<2; ++p) {
            auto& sites=stripes[p];
            sites.resize(local.width+1);
            for (const auto& d : p ? local.p : local.n) {
                sites[d.x] = d.flipped ? d.fet.source : d.fet.drain;
                sites[d.x+1] = d.fet.gate;
                sites[d.x+2] = d.flipped ? d.fet.drain : d.fet.source;
            }
        }
        // setBlockVar materializes the width and both edge tuples before x.
        const auto block_width = ctx.int_val(local.width);
        std::array<z3::expr,2> left{ctx.int_val(net_ids.at(stripes[0].front())),
                                     ctx.int_val(net_ids.at(stripes[1].front()))};
        std::array<z3::expr,2> right{ctx.int_val(net_ids.at(stripes[0].back())),
                                      ctx.int_val(net_ids.at(stripes[1].back()))};
        const auto x = ctx.int_const((name+"_x").c_str());
        opt.add(x>=0);
        opt.add(x<=max_x);
        opt.add(x%2==0);
        const auto flip = ctx.bool_const((name+"_flip").c_str());
        BlockVar v{x, flip, ctx.bool_const((name+"_o_l").c_str()), ctx.bool_const((name+"_o_r").c_str()),
                   block_width, left, right, local.width,rows[i]};
        for (int p=0; p<2; ++p) {
            v.left[p] = z3::ite(flip==ctx.bool_val(false),left[p],right[p]);
            v.right[p] = z3::ite(flip==ctx.bool_val(false),right[p],left[p]);
            const auto& sites=stripes[p];
            for (int t=0; t<=local.width; ++t) {
                const auto& net=sites[t];
                if (net.empty() || is_supply(net)) continue;
                locations[net].emplace_back(i,t);
            }
        }
        vars.push_back(v);
    }
    block_spacing(opt,vars);
    opt.add(width>=0);
    const int fixed_width_nm=config.fixed_width_nm;
    if (fixed_width_nm) opt.add(width==2*(fixed_width_nm/57-2));
    for (const auto& b : vars) opt.add(width>=b.x+b.extent);
    if (feedback && nrows>1) {
        // Automatic 3+-row generation reserves four extra sites after placement.
        const int extra_columns=!fixed_width_nm && nrows>=3 ? 8 : 0;
        opt.add(width%2==0);
        constrain_h240_od_edges(opt,blocks,vars,nrows,width+extra_columns);
    }
    if (!fixed_width_nm) opt.minimize(width);
    const auto wire = ctx.int_const("horizontal_wl");
    auto hpwl = ctx.int_val(0);
    for (const auto& net : ordered_nets) {
        if (net.empty() || is_supply(net)) continue;
        const auto& pins = locations[net];
        auto lo = ctx.int_const((net+"_lb").c_str()), hi = ctx.int_const((net+"_rb").c_str());
        auto length = ctx.int_const((net+"nhwl").c_str());
        opt.add(lo >= 0); opt.add(hi <= max_x); opt.add(lo <= hi); opt.add(length == hi-lo);
        auto covers = [&](const z3::expr& x) { return lo <= x && hi >= x; };
        for (const auto& [index,t] : pins) {
            const auto& v = vars[index];
            opt.add(z3::ite(v.flip,covers(v.x+(v.width-t)),covers(v.x+t)));
        }
        const auto next = hpwl + length;
        hpwl = next;
    }
    opt.add(wire == hpwl);
    opt.minimize(wire);
    z3::expr_vector decisions(ctx);
    for (const auto& b:vars) { decisions.push_back(b.x); decisions.push_back(b.flip); }
    auto read=[&](const z3::model& model) {
        Placement out;
        out.width=model.eval(width).get_numeral_int();
        out.reported_width=out.width+1;
        for (size_t i=0;i<vars.size();++i) {
            int x=model.eval(vars[i].x).get_numeral_int();
            bool flip=model.eval(vars[i].flip,true).is_true();
            for (const auto* side : {&blocks[i].n,&blocks[i].p}) {
                for (auto d : *side) {
                    d.row=rows[i];
                    if (flip) {
                        d.x=vars[i].width-d.x-2;
                        d.flipped=!d.flipped;
                    }
                    d.x+=x;
                    (d.fet.pmos ? out.p : out.n).push_back(std::move(d));
                }
            }
        }
        auto by_site=[](const Placed& a,const Placed& b){return std::tie(a.row,a.x)<std::tie(b.row,b.x);};
        std::sort(out.n.begin(),out.n.end(),by_site);
        std::sort(out.p.begin(),out.p.end(),by_site);
        return out;
    };
    if (!feedback || nrows==1) return placement::solve_pool(opt,decisions,feedback,read);

    // Count the simultaneous horizontal mirror once. Exclude each tested flip
    // pattern at any translation, and the complete order after two patterns.
    auto matches_order=[&](const BlockOrder& order,bool mirrored) {
        auto matches=ctx.bool_val(true);
        for (const auto& band:order) for (size_t j=1;j<band.size();++j) {
            const auto& left=vars[band[j-1]].x;
            const auto& right=vars[band[j]].x;
            matches=matches && (mirrored ? left>right : left<right);
        }
        return matches;
    };
    auto exclude=[&](const BlockOrder& order,const std::vector<bool>& flips,bool whole_order) {
        for (bool mirrored:{false,true}) {
            auto matches=matches_order(order,mirrored);
            if (!whole_order) for (size_t i=0;i<vars.size();++i)
                matches=matches && (vars[i].flip==ctx.bool_val(flips[i]!=mirrored));
            opt.add(!matches);
        }
    };
    for (const auto& [order,patterns]:search.flips) {
        if (patterns.size()>=2) exclude(order,patterns.front(),true);
        else for (const auto& flips:patterns) exclude(order,flips,false);
    }
    for (;;) {
        placement::remaining(opt,feedback);
        if (cancelled(feedback)) return std::nullopt;
        const auto status=opt.check();
        if (status==z3::unsat) {
            search.exhausted=order_limit>2 || search.flips.empty();
            search_log("block-order unsat distinct=",search.flips.size());
            return std::nullopt;
        }
        if (status!=z3::sat) throw std::runtime_error("block-order solver unknown/timeout");
        const auto model=opt.get_model();
        BlockOrder order(nrows);
        std::vector<int> x;
        std::vector<bool> flips;
        for (size_t i=0;i<vars.size();++i) {
            order[rows[i]].push_back(i);
            x.push_back(model.eval(vars[i].x).get_numeral_int());
            flips.push_back(model.eval(vars[i].flip,true).is_true());
        }
        for (auto& band:order)
            std::sort(band.begin(),band.end(),[&](size_t a,size_t b){return x[a]<x[b];});
        BlockOrder mirror=order;
        for (auto& band:mirror) std::reverse(band.begin(),band.end());
        if (mirror<order) {order=std::move(mirror);flips.flip();}
        auto& patterns=search.flips[order];
        patterns.push_back(flips);
        const auto& canonical=order;
        std::ostringstream line;
        line<<"block-order signature=";
        for (size_t r=0;r<canonical.size();++r) {
            if (r) line<<'/';
            for (size_t j=0;j<canonical[r].size();++j) line<<(j?",":"")<<canonical[r][j];
        }
        line<<" flip_attempt="<<patterns.size()<<" distinct="<<search.flips.size();
        search_log(line.str());
        auto p=read(model);
        if (feedback->try_route(p)) return p;
        if (search.flips.size()>=order_limit) return std::nullopt;
        exclude(order,flips,order_limit==2 || patterns.size()>=2);
    }
}

}

static std::optional<Placement> rigid_orders(const Cell& cell,const Config& config,const PlacementFeedback* feedback,
                                            std::vector<Placement>* single_row_orders,const placement::Publish& publish) {
    const bool multi_h240=config.rows>1;
    auto groups = multi_h240 ? placement::components_for_h240(cell,config.rows) : single_row_components(cell);
    std::cout << "Partitioning------ \n";
    for (const auto& group : groups) {
        for (auto index : group) std::cout << index << ' ';
        std::cout << "size: " << group.size() << '\n';
    }
    std::cout << "disperseTransistors to " << groups.size() << std::endl;
    if (feedback) search_log("whole_block_eligible_rows=",std::min(groups.size(),size_t(config.rows))," requested_rows=",config.rows);
    if (groups.size()<size_t(config.rows)) return {};
    std::vector<std::vector<Placement>> candidates;
    // The one-row subset DP ranks device orders before its router opens
    // PODE breaks on the assembled order. Preserve those compact coordinates
    // separately from physically admitted rigid profiles.
    std::vector<Placement> order_hints;
    const bool order_only=!multi_h240 && !config.fixed_width_nm && (!feedback || !feedback->try_route);
    for (const auto& group : groups) {
        if (cancelled(feedback)) return {};
        Placement* hint=order_only ? &order_hints.emplace_back() : nullptr;
        const size_t block=candidates.size();
        if (feedback) search_log("local block ",block," devices=",group.size());
        if (!multi_h240 && groups.size()==1)
            candidates.push_back(placement::local_candidates(cell,cell,config,feedback,block,hint));
        else candidates.push_back(partial_placement(cell,group,config,feedback,block,hint));
        if (candidates.back().empty()) {
            search_log("rigid branch exhausted block=",block," candidates=0");
            return {};
        }
        if (hint && !hint->width) *hint=candidates.back().front();
        search_log("local result block=",block," candidates=",candidates.back().size(),
                   " width_columns=",candidates.back().front().width);
    }
    if (!multi_h240 && groups.size()==1) {
        auto primary=std::move(candidates.front().front());
        if (single_row_orders && !config.fixed_width_nm &&
            primary.width>2*int(std::max(primary.n.size(),primary.p.size()))) {
            auto trails=placement::row_trail_candidates(cell,config,feedback);
            for (auto& p:trails) if (p.width<primary.width) single_row_orders->push_back(std::move(p));
        }
        return primary;
    }
    // A shorter split-gate block can require two contacts at a gate site.
    // Compare the shared-gate optimum with shorter Euler paths only when
    // there is a real width tradeoff. Rank both archives at the routed width.
    const bool use_portfolio=feedback && multi_h240 && config.global_placer=="sa" && !config.negotiated_routing;
    std::vector<std::vector<Placement>> compact;
    if (use_portfolio && std::any_of(candidates.begin(),candidates.end(),[](const auto& choices) {
        return std::any_of(choices.begin()+1,choices.end(),[&](const auto& p){return p.width<choices.front().width;});
    })) {
        compact=candidates;
        for (size_t i=0;i<candidates.size();++i) {
            auto& choices=candidates[i];
            const int width=choices.front().width;
            choices.erase(std::remove_if(choices.begin(),choices.end(),[&](const auto& p){return p.width<width;}),choices.end());
            auto& shapes=compact[i];
            std::stable_sort(shapes.begin(),shapes.end(),[](const auto& a,const auto& b){return a.width<b.width;});
        }
    }
    // If most blocks have several internal geometries, sample both compact
    // objectives on the first pass. Otherwise spend that effort on the next
    // row assignment, where the many fixed-shape blocks can move independently.
    const auto flexible=std::count_if(compact.begin(),compact.end(),[](const auto& shapes){return shapes.size()>1;});
    const bool shape_rich=size_t(flexible)*2>=compact.size();
    const bool distinct=!compact.empty();
    std::vector<Placement> blocks;
    for (const auto& shapes:config.fixed_width_nm && distinct ? compact : candidates)
        blocks.push_back(shapes.front());
    if (order_only) blocks=std::move(order_hints);
    const int usable = std::min(static_cast<int>(blocks.size()), config.rows);
    std::optional<Placement> result;
    if (feedback && config.sat_fallback && config.rows==2 && usable==2 && config.fixed_width_nm) {
        auto seeds=n7::aligned_row_seeds(blocks,2*(config.fixed_width_nm/57-2));
        if (!seeds.empty()) search_log("netlist-aligned placements=",seeds.size());
        for (const auto& p:seeds) {
            if (cancelled(feedback) || std::chrono::steady_clock::now()>=feedback->deadline) break;
            if (feedback->try_route(p)) return p;
        }
        if (!cancelled(feedback) && !seeds.empty() && feedback->finish_seed_batch)
            if (auto accepted=feedback->finish_seed_batch()) return *accepted;
    }
    Placement stitched{};
    assign_rows(cell,groups,blocks,usable,config,feedback,[&](const auto& rows,unsigned quota,OrderSearch& search,bool) {
        if (cancelled(feedback)) return true;
        search_log("RowAssignmentCluster : ",cell.name," : ",usable);
        for (size_t i=0;i<rows.size();++i) search_log("cluster_",i," : ",rows[i]);
        if (feedback && usable>1 && config.global_placer=="sa") {
            const unsigned orders=distinct ? quota/2 : quota;
            const auto visit=search.visits++;
            auto submit=[&](std::vector<Placement> batch) {
                if (publish) publish(std::move(batch));
                else {
                    std::vector<std::vector<Placement>> ready;
                    ready.push_back(std::move(batch));
                    result=placement::route_width_cohort(ready,*feedback);
                }
            };
            submit(placement::sa_layouts(cell,candidates,rows,config,*feedback,orders,search.submitted,
                                         distinct && orders==1,visit));
            if (distinct && !result && !cancelled(feedback))
                submit(placement::sa_layouts(cell,compact,rows,config,*feedback,shape_rich ? std::max(2u,orders) : orders,
                                             search.compact_submitted,false,visit));
        } else result=global_placement(cell,blocks,rows,usable,feedback,config,quota,search,single_row_orders ? &stitched : nullptr);
        return result.has_value();
    });
    if (result && single_row_orders && !multi_h240 && !config.fixed_width_nm && groups.size()>1) {
        *single_row_orders=placement::single_row_portfolio(cell,*result,blocks,feedback);
        if (stitched.width) {
            placement::separate_pode_ends(stitched);
            single_row_orders->push_back(std::move(stitched));
        }
    }
    return result;
}

Placement place(const Cell& cell,const Config& config,const PlacementFeedback* feedback,std::vector<Placement>* single_row_orders) {
    if (config.rows<1 || cell.devices.empty()) throw std::runtime_error("placement requires devices and positive rows");
    Z3_global_param_set("opt.enable_sat","true");
    Z3_global_param_set("timeout",config.seconds ? "5000000" : "0");
    Z3_global_param_set("model","true");

    auto trails=[&](const PlacementFeedback& budget,const placement::Publish& publish) {
        auto stacks=placement::stack_trail_candidates(cell,config,budget);
        const bool has_stack=!stacks.empty();
        if (has_stack) {
            search_log("stack-trails candidates=",stacks.size()," best_cpp=",n7::width(stacks.front())/n7::pitch);
            publish(std::move(stacks));
        }
        auto ready=placement::row_trail_candidates(cell,config,&budget);
        const size_t lanes=2*size_t(config.rows);
        const int dense=2*int((cell.devices.size()+lanes-1)/lanes);
        if (!has_stack && config.rows>=2 && !config.fixed_width_nm && !config.sat_fallback &&
            !config.negotiated_routing && (ready.empty() || ready.front().width>dense)) {
            unsigned seed=1;
            if (const char* value=std::getenv("STDGEN_SEED")) seed=std::stoul(value);
            auto dual=placement::paired_trail_candidates(cell,config,budget,seed);
            if (!dual.empty()) {
                search_log("paired-trails candidates=",dual.size()," best_cpp=",n7::width(dual.front())/n7::pitch);
                if (dual.front().route_seeds) {
                    std::vector<Placement> witness;
                    witness.push_back(std::move(dual.front()));
                    publish(std::move(witness));
                    dual.erase(dual.begin());
                }
                ready.insert(ready.begin(),std::make_move_iterator(dual.begin()),std::make_move_iterator(dual.end()));
            }
        }
        if (!ready.empty()) search_log("row-trails candidates=",ready.size()," best_cpp=",n7::width(ready.front())/n7::pitch);
        publish(std::move(ready));
    };
    if (config.rows>1 && feedback && config.global_placer=="sa") {
        auto rigid=[&](const PlacementFeedback& budget,const placement::Publish& publish) {
            auto local=budget;
            local.try_route=[&](const Placement& p){publish({p});return false;};
            try {
                rigid_orders(cell,config,&local,nullptr,publish);
            } catch (const placement::PoolExhausted& e) {
                search_log("rigid branch exhausted ",e.what());
            }
        };
        auto tiles=[&](const PlacementFeedback& budget,const placement::Publish& publish) {
            placement::partition_tiles(cell,config,budget,publish);
        };
        placement::Contract contract;
        if (feedback->refinement_floor && !config.fixed_width_nm && !config.negotiated_routing)
            contract=[&](const Placement& parent,int width,size_t limit,Config::Clock::time_point until) {
                return placement::refinement_batch(cell,config,parent,width,limit,until);
            };
        if (auto found=placement::service_producers(*feedback,{tiles,trails,rigid},contract)) return *found;
    } else {
        PlacementFeedback budget{config.deadline,{}};
        if (!feedback && config.rows==1) feedback=&budget;
        if (auto p=rigid_orders(cell,config,feedback,single_row_orders,{})) return *p;
        if (config.rows==1) {
            auto orders=placement::row_trail_candidates(cell,config,feedback);
            if (orders.empty()) orders=n7::island_orders(cell,true,feedback->deadline);
            if (feedback->try_route) {
                for (const auto& p:orders) if (feedback->try_route(p)) return p;
            } else if (!orders.empty()) {
                auto primary=orders.front();
                if (single_row_orders) *single_row_orders=std::move(orders);
                return primary;
            }
        }
    }
    throw std::runtime_error("all eligible placement producers exhausted");
}
}
