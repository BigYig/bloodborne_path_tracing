// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>

namespace Vulkan::Rt {

// Use the held-copy diagnostic's 10 m extent limit to reject runaway geometry.
inline constexpr float HeldPoseExtentLimit = 10.0f;

inline bool SamePoseRegion(const std::array<float, 6>& held, const std::array<float, 6>& live) {
    double held_volume = 1.0;
    double live_volume = 1.0;
    double shared_volume = 1.0;
    for (int axis = 0; axis < 3; ++axis) {
        const float held_min = held[axis], held_max = held[axis + 3];
        const float live_min = live[axis], live_max = live[axis + 3];
        const float held_extent = held_max - held_min;
        const float live_extent = live_max - live_min;
        if (!(held_extent > 0.0f && held_extent <= HeldPoseExtentLimit &&
              live_extent > 0.0f && live_extent <= HeldPoseExtentLimit)) {
            return false;
        }
        const float shared_extent =
            std::min(held_max, live_max) - std::max(held_min, live_min);
        // Cover at least two thirds of the smaller span on every axis to reject grazing boxes.
        if (3.0f * shared_extent < 2.0f * std::min(held_extent, live_extent)) {
            return false;
        }
        held_volume *= held_extent;
        live_volume *= live_extent;
        shared_volume *= shared_extent;
    }
    // Cover at least half of the union to reject small meshes contained in unrelated boxes.
    return 2.0 * shared_volume >= held_volume + live_volume - shared_volume;
}

} // namespace Vulkan::Rt
