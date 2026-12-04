#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace stdgen::placement {

// Offsets stand in for Net_P* when reconstructing the placer’s hash iteration.
// The parser touches these x86-64 glibc allocation paths while reading the CDL.
class ParserArena {
public:
    struct Slot {
        std::size_t bytes = 0;
        std::size_t offset = 0;
    };

    Slot take(std::size_t request) {
        if (request == 0) return {};
        const std::size_t bytes = std::max<std::size_t>(32, (request + 8 + 15) & ~std::size_t(15));
        if (bytes <= cache_limit) {
            auto& cache = thread_cache[bytes / 16];
            if (!cache.empty()) return {bytes, pop(cache)};
            if (bytes <= fast_limit) {
                auto& overflow = fast_bins[bytes / 16];
                if (!overflow.empty()) {
                    const auto offset = pop(overflow);
                    while (cache.size() < cache_count && !overflow.empty())
                        cache.push_back(pop(overflow));
                    return {bytes, offset};
                }
            }
        }

        auto fit = by_size.lower_bound({bytes, 0});
        if (fit == by_size.end()) {
            const auto offset = next_offset;
            next_offset += bytes;
            return {bytes, offset};
        }
        const auto [available, offset] = *fit;
        by_size.erase(fit);
        by_offset.erase(offset);
        if (available - bytes < 32) return {available, offset};
        add_free(offset + bytes, available - bytes);
        return {bytes, offset};
    }

    void release(Slot slot) {
        if (slot.bytes == 0) return;
        if (slot.bytes <= cache_limit) {
            auto& cache = thread_cache[slot.bytes / 16];
            if (cache.size() < cache_count) {
                cache.push_back(slot.offset);
                return;
            }
            if (slot.bytes <= fast_limit) {
                fast_bins[slot.bytes / 16].push_back(slot.offset);
                return;
            }
        }
        // A growing vector of cells frees its old backing array. Later net
        // and device records can occupy slices of that same span.
        auto next = by_offset.lower_bound(slot.offset);
        if (next != by_offset.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == slot.offset) {
                slot.offset = prev->first;
                slot.bytes += prev->second;
                by_size.erase({prev->second, prev->first});
                by_offset.erase(prev);
            }
        }
        if (next != by_offset.end() && slot.offset + slot.bytes == next->first) {
            slot.bytes += next->second;
            by_size.erase({next->second, next->first});
            by_offset.erase(next);
        }
        add_free(slot.offset, slot.bytes);
    }

private:
    static constexpr std::size_t cache_count = 7;
    static constexpr std::size_t cache_limit = 1040;
    static constexpr std::size_t fast_limit = 128;
    std::array<std::vector<std::size_t>, cache_limit / 16 + 1> thread_cache;
    std::array<std::vector<std::size_t>, fast_limit / 16 + 1> fast_bins;
    std::map<std::size_t, std::size_t> by_offset;
    std::set<std::pair<std::size_t, std::size_t>> by_size;
    std::size_t next_offset = 16;

    static std::size_t pop(std::vector<std::size_t>& slots) {
        const auto offset = slots.back();
        slots.pop_back();
        return offset;
    }

    void add_free(std::size_t offset, std::size_t bytes) {
        by_size.emplace(bytes, offset);
        by_offset.emplace(offset, bytes);
    }
};

} // namespace stdgen::placement
