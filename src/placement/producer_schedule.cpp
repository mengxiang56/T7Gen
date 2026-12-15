#include "placement/producer_schedule.hpp"
#include "placement/layout_key.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <thread>

namespace stdgen::placement {
std::optional<Placement> service_producers(const PlacementFeedback& feedback,const std::vector<Producer>& producers,
                                           const Contract& contract) {
    using Clock=Config::Clock;
    struct Lane {
        struct Batch {
            std::vector<Placement> layouts;
            size_t cursor=0;
        };
        std::deque<Batch> ready;
        int narrowest() const {
            int width=std::numeric_limits<int>::max();
            for (const auto& batch:ready) width=std::min(width,batch.layouts[batch.cursor].width);
            return width;
        }
        bool finish_seeds=false;
        Clock::duration consumed{};
        bool done=false;
    };
    // Edits are produced synchronously from the last verified solution.
    // They enter the same queue, with the same worker and acceptance limits.
    const size_t edits=producers.size();
    // A fully routed proposal may still fail printing. Give it a bounded
    // slot of its own so partial assemblies cannot block its first check.
    const size_t complete=edits+1;
    std::vector<Lane> lanes(complete+1);
    lanes[edits].done=lanes[complete].done=true;
    std::vector<std::thread> workers;
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic<bool> stop{false};
    const auto deadline=feedback.deadline;
    const size_t capacity=std::max(size_t(1),feedback.batch_workers);
    auto cancelled=[&]{return stop.load() || Clock::now()>=deadline || (feedback.cancelled && feedback.cancelled());};
    auto join=[&] {
        { std::lock_guard lock(mutex); stop=true; }
        wake.notify_all();
        for (auto& worker:workers) worker.join();
    };
    std::exception_ptr error;
    std::optional<Placement> accepted;
    try {
        for (size_t i=0;i<producers.size();++i) workers.emplace_back([&,i] {
            try {
                PlacementFeedback budget{deadline,{}};
                budget.cancelled=cancelled;
                if (feedback.finish_seed_batch) budget.finish_seed_batch=[&,i]() -> std::optional<Placement> {
                    std::unique_lock lock(mutex);
                    lanes[i].finish_seeds=true;
                    wake.notify_all();
                    wake.wait_until(lock,deadline,[&]{return cancelled() || !lanes[i].finish_seeds;});
                    return {};
                };
                producers[i](budget,[&](std::vector<Placement> batch) {
                    if (batch.empty()) return;
                    std::stable_sort(batch.begin(),batch.end(),[](const auto& a,const auto& b){return a.width<b.width;});
                    auto first=std::stable_partition(batch.begin(),batch.end(),[](const Placement& p) {
                        if (!p.route_seeds || p.route_seeds->empty()) return false;
                        std::set<std::string_view> names;
                        for (const auto& tree:*p.route_seeds)
                            if (!tree.connected || !names.insert(tree.name).second) return false;
                        return true;
                    });
                    std::unique_lock lock(mutex);
                    auto submit=[&](size_t lane,std::vector<Placement> items) {
                        if (items.empty()) return;
                        wake.wait_until(lock,deadline,[&]{return cancelled() || lanes[lane].ready.size()<capacity;});
                        if (cancelled()) return;
                        lanes[lane].ready.push_back({std::move(items),0});
                        wake.notify_all();
                    };
                    if (first!=batch.begin()) {
                        submit(complete,{std::make_move_iterator(batch.begin()),std::make_move_iterator(first)});
                        batch.erase(batch.begin(),first);
                    }
                    submit(i,std::move(batch));
                });
            } catch (...) {
                std::lock_guard lock(mutex);
                if (!error) error=std::current_exception();
            }
            { std::lock_guard lock(mutex); lanes[i].done=true; }
            wake.notify_all();
        });
        size_t wave=0;
        while (!cancelled()) {
            std::vector<Placement> batch;
            size_t selected=0;
            const bool peers=accepted && feedback.compare_wiring && feedback.compare_wiring();
            {
                std::unique_lock lock(mutex);
                wake.wait_until(lock,deadline,[&] {
                    if (cancelled() || error) return true;
                    // A wide batch can hide the producer's next, narrower
                    // assignment. Release its queue slot before waiting.
                    bool ready=false,done=true;
                    for (auto& lane:lanes) {
                        if (accepted) {
                            auto& q=lane.ready;
                            auto rejected=std::remove_if(q.begin(),q.end(),[&](const auto& b) {
                                const auto width=b.layouts[b.cursor].width;
                                return width>accepted->width || (!peers && width==accepted->width);
                            });
                            if (rejected!=q.end()) {
                                q.erase(rejected,q.end());
                                wake.notify_all();
                            }
                        }
                        ready=ready || !lane.ready.empty() || lane.finish_seeds;
                        done=done && lane.done;
                    }
                    return ready || done;
                });
                if (error) std::rethrow_exception(error);
                if (cancelled()) break;
                auto finished=std::find_if(lanes.begin(),lanes.end(),[](const auto& lane){
                    return lane.finish_seeds && lane.ready.empty();
                });
                if (finished!=lanes.end()) {
                    const bool pending=!accepted;
                    if (pending) {
                        lock.unlock();
                        accepted=feedback.finish_seed_batch();
                        lock.lock();
                    }
                    finished->finish_seeds=false;
                    wake.notify_all();
                    if (pending && accepted) break;
                    continue;
                }
                bool ready=false;
                // Reserve a service wave for the least-served ready producer
                // per worker-width cycle. Other waves prefer smaller contours.
                const bool fair=(wave++%capacity)==0;
                auto priority=[&](size_t i) {
                    // Give assemblies with routed subtrees a chance even
                    // when unrouted shapes have narrower outlines.
                    bool seeded=!fair && std::any_of(lanes[i].ready.begin(),lanes[i].ready.end(),
                        [](const auto& b){return bool(b.layouts[b.cursor].route_seeds);});
                    // Same-width comparisons only use capacity left over
                    // after contractions and narrower proposals.
                    const int width=lanes[i].narrowest();
                    // At equal width favor lighter inter-row demand. Fair
                    // waves still admit heavily shared gates and late lanes.
                    int cut=0;
                    if (!fair && !seeded) {
                        cut=std::numeric_limits<int>::max();
                        for (const auto& b:lanes[i].ready)
                            if (b.layouts[b.cursor].width==width)
                                cut=std::min(cut,signal_counts(b.layouts[b.cursor]).crossings);
                    }
                    return std::make_tuple(accepted && width==accepted->width,i!=complete,accepted && i!=edits,
                                           !seeded,fair ? 0:width,cut,lanes[i].consumed,width);
                };
                for (size_t i=0;i<lanes.size();++i)
                    if (!lanes[i].ready.empty() && (!ready || priority(i)<priority(selected))) {selected=i;ready=true;}
                if (!ready) break;
                auto& queue=lanes[selected].ready;
                // Preserve the smaller perturbation first, then the
                // two-site contraction if the first could not be routed.
                const int width=selected==edits ? queue.front().layouts[queue.front().cursor].width
                                                : lanes[selected].narrowest();
                while (!queue.empty() && batch.size()<capacity) {
                    // At a width, serve one layout from each assignment
                    // before returning to its electrical phases.
                    auto it=selected==edits ? queue.begin():std::min_element(queue.begin(),queue.end(),[](const auto& a,const auto& b) {
                        return std::tie(a.layouts[a.cursor].width,a.cursor)<std::tie(b.layouts[b.cursor].width,b.cursor);
                    });
                    if (it->layouts[it->cursor].width!=width) break;
                    batch.push_back(std::move(it->layouts[it->cursor++]));
                    if (it->cursor==it->layouts.size()) queue.erase(it);
                }
                wake.notify_all();
            }
            auto begin=Clock::now();
            std::optional<Placement> result;
            if (feedback.try_route_batch) result=feedback.try_route_batch(batch);
            else for (const auto& p:batch) if (feedback.try_route(p)) {result=p;break;}
            lanes[selected].consumed+=(Clock::now()-begin)*batch.size();
            if (!result || (accepted && result->width>accepted->width)) continue;
            if (accepted && result->width==accepted->width) {
                if (peers) accepted=std::move(result);
                continue;
            }
            accepted=std::move(result);
            if (!feedback.refinement_floor || (accepted->width<=*feedback.refinement_floor &&
                !(feedback.compare_wiring && feedback.compare_wiring()))) break;
            if (contract) {
                auto& ready=lanes[edits].ready;
                ready.clear();
                // A one-site shrink can be impossible across a PODE pair
                // even though a two-site shrink can close the break.
                // One final same-width batch may improve metal span. It
                // never recursively spawns more peers or displaces shrinks.
                for (int delta:{2,4,0}) {
                    if (!delta && (!accepted->route_seeds || !feedback.compare_wiring ||
                                   !feedback.compare_wiring())) break;
                    int target=accepted->width-delta;
                    if (cancelled()) break;
                    if (target<*feedback.refinement_floor) continue;
                    auto proposals=contract(*accepted,target,capacity,deadline);
                    if (!proposals.empty()) ready.push_back({std::move(proposals),0});
                }
            }
        }
    } catch (...) {join();throw;}
    join();
    if (error) std::rethrow_exception(error);
    return accepted;
}
}
