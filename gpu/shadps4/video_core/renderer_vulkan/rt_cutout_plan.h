// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

#include "rt_cache_policy.h"

namespace Vulkan::Rt {

// One row per cache slot followed by one 64-bit mask per triangle. Only the completed
// prefix of a row can be read. Refit updates leave the captured UVs and indices intact.
class CutoutPlan {
public:
    static constexpr uint32_t Entries = Budget{}.entries;
    static constexpr uint32_t Capacity = 2u << 20;
    static constexpr uint32_t AlphaVertices = 6u << 20;
    static constexpr uint32_t WorldRingVertices = 1u << 21;

    struct Row {
        uint32_t base{}, count{};
    };
    static_assert(sizeof(Row) == 8);

    struct Job {
        uint32_t entry, first, base, vertices, count;
    };

    std::array<Row, Entries> table{};
    std::vector<Job> jobs;

    bool Update(std::span<const Entry> entries, uint64_t generation,
                const std::bitset<512>& copied_layers) {
        jobs.clear();
        bool changed = !initialized || current_generation != generation;
        if (changed) {
            table.fill({});
            used = 0;
            current_generation = generation;
            initialized = true;
        }

        constexpr uint32_t MaxTriangles = 8192;
        constexpr size_t MaxJobs = 32;
        uint32_t remaining = MaxTriangles;
        const uint32_t slots = uint32_t(std::min<size_t>(entries.size(), Entries));
        for (uint32_t slot = slots; slot < previous_slots; ++slot) {
            changed |= table[slot].count != 0;
            table[slot] = {};
        }
        previous_slots = slots;

        for (uint32_t slot = 0; slot < slots; ++slot) {
            const Entry& entry = entries[slot];
            Row& row = table[slot];
            const bool valid = HasStableStorage(entry) && entry.alpha_layer < copied_layers.size() &&
                               copied_layers[entry.alpha_layer];
            // Invalidations must reach the GPU even after the frame's build budget is spent.
            if (row.count && (serials[slot] != entry.serial || !valid)) {
                row = {};
                changed = true;
            }
            if (!valid || !remaining || jobs.size() == MaxJobs || entry.hidden || entry.gone ||
                entry.superseded || !entry.shape.measured || entry.shape.sheet ||
                !(entry.shape.area > 0.0f) || !std::isfinite(entry.shape.area)) {
                continue;
            }
            const uint32_t triangles = entry.indices / 3;
            if (row.count == triangles) {
                continue;
            }
            // Reserve a contiguous range so the trace can use smaller batches as they finish.
            if (!row.count) {
                if (triangles > Capacity - used) {
                    continue;
                }
                row.base = Entries + used;
                used += triangles;
                serials[slot] = entry.serial;
            }
            const uint32_t count = std::min(remaining, triangles - row.count);
            jobs.push_back({slot, row.count, row.base, entry.vertices, count});
            row.count += count;
            remaining -= count;
            changed = true;
        }
        return changed;
    }

private:
    static bool HasStableStorage(const Entry& entry) {
        constexpr uint64_t IndexCapacity = Budget{}.indices;
        return entry.ready && entry.alpha && entry.alpha_tested && !entry.dynamic &&
               !entry.movable && !entry.gpu_root && !entry.probation && !entry.evicted &&
               !entry.ForwardPane() && entry.vertices >= 3 && entry.indices >= 3 &&
               entry.indices % 3 == 0 && entry.alpha_vertex_offset <= AlphaVertices &&
               entry.vertices <= AlphaVertices - entry.alpha_vertex_offset &&
               entry.vertex_offset == WorldRingVertices + entry.alpha_vertex_offset &&
               entry.index_offset <= IndexCapacity &&
               entry.indices <= IndexCapacity - entry.index_offset;
    }

    std::array<uint32_t, Entries> serials{};
    uint64_t current_generation{};
    uint32_t used{}, previous_slots{};
    bool initialized{};
};

} // namespace Vulkan::Rt
