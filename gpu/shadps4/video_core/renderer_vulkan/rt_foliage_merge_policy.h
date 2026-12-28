// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "rt_tree_overlap.h"

namespace Vulkan::Rt {

// A group reads persistent alpha positions and keeps each member's original index and alpha row.
inline bool CanMergeFoliage(const Entry& e, uint64_t world_ring_vertices,
                            uint64_t alpha_capacity, uint64_t index_capacity) {
    if (!e.ready || !e.bounded || !e.alpha || !e.alpha_tested || e.dynamic || e.movable ||
        e.gpu_root || e.hidden || e.gone || e.superseded || e.probation || e.evicted ||
        e.ForwardPane() || !e.shape.measured || e.shape.sheet || !(e.shape.area > 0.0f) ||
        !std::isfinite(e.shape.area) || IsCachedTreeCandidate(e) ||
        e.vertices < 3 || e.indices < 3 || e.indices % 3 ||
        e.vertex_offset < world_ring_vertices ||
        e.vertex_offset - world_ring_vertices != e.alpha_vertex_offset ||
        e.alpha_vertex_offset > alpha_capacity ||
        e.vertices > alpha_capacity - e.alpha_vertex_offset ||
        e.index_offset > index_capacity || e.indices > index_capacity - e.index_offset) {
        return false;
    }
    for (int k = 0; k < 3; ++k) {
        if (!std::isfinite(e.min[k]) || !std::isfinite(e.max[k]) || e.min[k] > e.max[k] ||
            std::abs(e.min[k]) > 1e6f || std::abs(e.max[k]) > 1e6f) {
            return false;
        }
    }
    return true;
}

// A conversion that missed its per-entry refit left the two position sources out of sync.
inline constexpr bool FoliagePositionsStable(uint64_t frame, uint64_t last_write,
                                             uint64_t last_build, uint64_t settle_frames) {
    return last_build >= last_write && last_build <= frame && frame - last_build >= settle_frames;
}

} // namespace Vulkan::Rt
