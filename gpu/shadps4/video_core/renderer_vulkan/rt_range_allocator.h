// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: first-fit range allocator over [0, capacity) with coalescing free lists, for the RT
// arenas (docs/RT_SHADOWS.md, "Yharnam opened; eviction built"): evicted entries' space is
// reused instead of the arenas filling up for good. No Vulkan here;
// tests/test_rt_cache_policy.cpp covers it.
#pragma once

#include <cstdint>
#include <map>
#include <optional>

namespace Vulkan::Rt {

class RangeAllocator {
public:
    explicit RangeAllocator(uint64_t capacity_) : capacity{capacity_} {}

    /// First fit from the freed ranges, else from the bump head. nullopt: full.
    std::optional<uint64_t> Allocate(uint64_t count) {
        if (count == 0 || count > capacity) {
            return std::nullopt;
        }
        for (auto it = free_ranges.begin(); it != free_ranges.end(); ++it) {
            if (it->second < count) {
                continue;
            }
            const uint64_t offset = it->first;
            const uint64_t rest = it->second - count;
            free_ranges.erase(it);
            if (rest) {
                free_ranges.emplace(offset + count, rest);
            }
            used += count;
            return offset;
        }
        if (head + count > capacity) {
            return std::nullopt;
        }
        const uint64_t offset = head;
        head += count;
        used += count;
        return offset;
    }

    /// Returns a range, coalescing with its neighbours; a range ending at the bump head gives
    /// the head back.
    void Free(uint64_t offset, uint64_t count) {
        if (count == 0) {
            return;
        }
        used -= count < used ? count : used;
        auto next = free_ranges.lower_bound(offset);
        if (next != free_ranges.begin()) {
            const auto prev = std::prev(next);
            if (prev->first + prev->second == offset) {
                offset = prev->first;
                count += prev->second;
                free_ranges.erase(prev);
            }
        }
        if (next != free_ranges.end() && offset + count == next->first) {
            count += next->second;
            free_ranges.erase(next);
        }
        if (offset + count == head) {
            head = offset;
        } else {
            free_ranges.emplace(offset, count);
        }
    }

    [[nodiscard]] uint64_t Used() const { return used; }
    [[nodiscard]] uint64_t Capacity() const { return capacity; }

    void Clear() {
        free_ranges.clear();
        head = used = 0;
    }

private:
    uint64_t capacity, head = 0, used = 0;
    std::map<uint64_t, uint64_t> free_ranges; ///< offset -> count, disjoint, coalesced
};

} // namespace Vulkan::Rt
