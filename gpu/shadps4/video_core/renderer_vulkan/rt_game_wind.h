// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's wind, measured from the mist and smoke it carries (docs/RT_SHADOWS.md,
// "Fog follows the game's wind").
//
// The game has no wind value to read: its WindWorld holds only the small sources on the
// characters, and its plants answer to those. But its mist sheets and smoke are drawn as point
// sprites that carry their world position and keep their place in the draw from one frame to
// the next, and they drift together, level and the same way. How far they moved in a frame is
// the wind as the player sees it.

#pragma once

#include <array>
#include <span>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class RtGameWind {
public:
    using Vec3 = std::array<float, 3>;

    /// One draw's sprites, in the draw's order (world positions).
    void AddDraw(std::span<const Vec3> positions);

    /// Ends the frame, `seconds` after the last one ended: pairs each draw's sprites with last
    /// frame's and eases the wind toward what they moved by.
    void EndFrame(float seconds);

    /// The sprites' common velocity (m/s, world space), eased over about half a second. Holds
    /// its last value while none are in view.
    [[nodiscard]] const Vec3& Velocity() const noexcept {
        return velocity;
    }
    /// How far the measurement can be trusted, 0-1: rises while sprites are followed, falls
    /// over a few seconds once none are.
    [[nodiscard]] float Confidence() const noexcept {
        return confidence;
    }
    /// The sprites followed in the last frame (for the log and the menu).
    [[nodiscard]] u32 Followed() const noexcept {
        return followed;
    }

private:
    std::vector<std::vector<Vec3>> draws, last_draws;
    std::array<std::vector<float>, 3> steps; // scratch: this frame's steps, an axis each
    Vec3 velocity{};
    float confidence = 0.0f;
    u32 followed = 0;
};

} // namespace Vulkan
