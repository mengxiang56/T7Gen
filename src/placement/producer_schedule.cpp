#include "placement/producer_schedule.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace stdgen::placement {
std::optional<Placement> service_producers(const PlacementFeedback& feedback,const std::vector<Producer>& producers) {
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
    std::vector<Lane> lanes(producers.size());
    std::vector<std::thread> workers;
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic<bool> stop{false};
    const auto start=Clock::now();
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
        for (size_t i=0;i<lanes.size();++i) workers.emplace_back([&,i] {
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
                    std::unique_lock lock(mutex);
                    wake.wait_until(lock,deadline,[&]{return cancelled() || lanes[i].ready.size()<capacity;});
                    if (cancelled()) return;
                    lanes[i].ready.push_back({std::move(batch),0});
                    wake.notify_all();
                });
            } catch (...) {
                std::lock_guard lock(mutex);
                if (!error) error=std::current_exception();
            }
            { std::lock_guard lock(mutex); lanes[i].done=true; }
            wake.notify_all();
        });
        size_t wave=0;
        auto until=deadline;
        std::optional<size_t> winner_lane;
        while (!cancelled() && Clock::now()<until) {
            std::vector<Placement> batch;
            size_t selected=0;
            {
                std::unique_lock lock(mutex);
                auto eligible=[&](size_t i) {
                    return !lanes[i].ready.empty() && (!accepted ||
                           (i!=*winner_lane && lanes[i].narrowest()<accepted->width));
                };
                wake.wait_until(lock,until,[&] {
                    if (cancelled() || error) return true;
                    for (const auto& lane:lanes) if (lane.finish_seeds && lane.ready.empty()) return true;
                    for (size_t i=0;i<lanes.size();++i) if (eligible(i)) return true;
                    // After closure only the next batch of each competing
                    // frontier can improve it. A wider ready batch ends its turn.
                    for (size_t i=0;i<lanes.size();++i) if (!lanes[i].done && lanes[i].ready.empty() &&
                        (!winner_lane || i!=*winner_lane)) return false;
                    return true;
                });
                if (error) std::rethrow_exception(error);
                if (cancelled() || Clock::now()>=until) break;
                auto finished=std::find_if(lanes.begin(),lanes.end(),[](const auto& lane){
                    return lane.finish_seeds && lane.ready.empty();
                });
                if (finished!=lanes.end()) {
                    lock.unlock();
                    accepted=feedback.finish_seed_batch();
                    lock.lock();
                    finished->finish_seeds=false;
                    wake.notify_all();
                    if (accepted) break;
                    continue;
                }
                bool ready=false;
                // Reserve a service wave for the least-served ready producer
                // per worker-width cycle. Other waves prefer smaller contours.
                const bool fair=(wave++%capacity)==0;
                auto priority=[&](size_t i) {
                    return std::make_tuple(fair ? 0 : lanes[i].narrowest(),
                                           lanes[i].consumed,lanes[i].narrowest());
                };
                for (size_t i=0;i<lanes.size();++i)
                    if (eligible(i) && (!ready || priority(i)<priority(selected))) {selected=i;ready=true;}
                if (!ready) break;
                auto& queue=lanes[selected].ready;
                const int width=lanes[selected].narrowest();
                while (!queue.empty() && batch.size()<capacity) {
                    // At a width, serve one layout from each assignment
                    // before returning to its electrical phases.
                    auto it=std::min_element(queue.begin(),queue.end(),[](const auto& a,const auto& b) {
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
            auto now=Clock::now();
            lanes[selected].consumed+=(now-begin)*batch.size();
            if (accepted) {
                if (result && result->width<accepted->width) accepted=std::move(result);
                break;
            }
            if (result) {
                accepted=std::move(result);
                if (!feedback.refinement_floor || accepted->width<=*feedback.refinement_floor) break;
                winner_lane=selected;
                until=std::min(deadline,now+(now-start));
            }
        }
    } catch (...) {join();throw;}
    join();
    if (error) std::rethrow_exception(error);
    return accepted;
}
}
