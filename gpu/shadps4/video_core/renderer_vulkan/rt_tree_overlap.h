// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cmath>

#include "rt_cache_policy.h"

namespace Vulkan::Rt {

inline constexpr bool IsLiveTreeBatch(uint64_t vs, uint64_t ps) {
    return uint32_t(vs) == 0xbc03d90cu && uint32_t(ps) == 0xdbeccd9cu;
}

// Explicit foliage marks override the shader-based defaults.
inline constexpr bool DynamicAlphaLeaf(int verdict, bool map_piece, uint64_t vs, uint64_t ps) {
    return verdict > 0 || (verdict == 0 && (map_piece || IsLiveTreeBatch(vs, ps)));
}

inline bool IsCachedTreeCandidate(const Entry& e) {
    return uint32_t(e.key.shader) == 0x3eaa5555u && uint32_t(e.pixel_shader) == 0xdbeccd9cu &&
           e.key.instances == 1 && e.ready && e.bounded && e.alpha_tested && e.alpha &&
           !e.dynamic && !e.movable && !e.evicted;
}

inline bool TreeReplaces(const Entry& e, uint32_t triangles, uint32_t vertices,
                         const std::array<float, 6>& box, uint64_t measured_frame) {
    if (!IsCachedTreeCandidate(e) || e.last_seen >= measured_frame ||
        e.created_frame >= measured_frame || vertices == 0 || e.vertices != vertices ||
        triangles == 0 || e.indices != uint64_t(triangles) * 3) {
        return false;
    }
    Entry live;
    for (int i = 0; i < 3; ++i) {
        live.min[i] = box[i];
        live.max[i] = box[i + 3];
        if (!std::isfinite(e.min[i]) || !std::isfinite(e.max[i]) || e.min[i] >= e.max[i] ||
            !std::isfinite(live.min[i]) || !std::isfinite(live.max[i]) ||
            live.min[i] >= live.max[i]) {
            return false;
        }
    }
    // Allow wind to move the leaves while requiring the live instance to cover the same tree.
    return BoxIou(e, live, 0.0) >= 0.7;
}

} // namespace Vulkan::Rt
