// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/rt_game_wind.h"

#include <algorithm>
#include <cmath>

namespace Vulkan {
namespace {

// A draw with fewer sprites says little, and a frame with fewer pairs in all is not a wind.
constexpr size_t FewestInDraw = 4, FewestPairs = 12;
// The most sprites kept of a frame (a draw holds up to 100; a view has a few hundred).
constexpr size_t MostSprites = 4096;
// A sprite that moved further in a frame is another sprite in its place (one died and the
// rest moved up, or the emitter wrapped it round the player).
constexpr float FurthestStep = 0.5f; // m
// Frames further apart than this are a pause or a load, not a step to measure across.
constexpr float LongestFrame = 0.1f; // s
constexpr float EaseSeconds = 0.5f;  // the wind follows the measurement over about this long
constexpr float TrustSeconds = 0.5f; // confidence rises over this long, and falls over
constexpr float ForgetSeconds = 3.0f;

float Median(std::vector<float>& values) {
    const auto middle = values.begin() + values.size() / 2;
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

} // namespace

void RtGameWind::AddDraw(std::span<const Vec3> positions) {
    size_t held = 0;
    for (const auto& draw : draws) {
        held += draw.size();
    }
    if (positions.size() < FewestInDraw || held + positions.size() > MostSprites) {
        return;
    }
    draws.emplace_back(positions.begin(), positions.end());
}

void RtGameWind::EndFrame(float seconds) {
    for (auto& axis : steps) {
        axis.clear();
    }
    // A draw is the same emitter's as last frame's draw in the same place of the frame when it
    // holds as many sprites; the median then sets aside the few that are not the same ones.
    const bool steady = seconds > 0.0f && seconds <= LongestFrame;
    if (steady && draws.size() == last_draws.size()) {
        for (size_t d = 0; d < draws.size(); ++d) {
            const auto& now = draws[d];
            const auto& before = last_draws[d];
            if (now.size() != before.size()) {
                continue;
            }
            for (size_t i = 0; i < now.size(); ++i) {
                const Vec3 step{now[i][0] - before[i][0], now[i][1] - before[i][1],
                                now[i][2] - before[i][2]};
                // Written so that a NaN step (a sprite with no position yet) does not pass:
                // one would leave the wind NaN for good.
                if (!(std::hypot(step[0], step[1], step[2]) <= FurthestStep)) {
                    continue;
                }
                for (size_t axis = 0; axis < 3; ++axis) {
                    steps[axis].push_back(step[axis]);
                }
            }
        }
    }
    followed = u32(steps[0].size());
    const float frame = std::clamp(seconds, 0.0f, LongestFrame);
    if (followed >= FewestPairs) {
        const float ease = 1.0f - std::exp(-frame / EaseSeconds);
        for (size_t axis = 0; axis < 3; ++axis) {
            velocity[axis] += (Median(steps[axis]) / seconds - velocity[axis]) * ease;
        }
        confidence = std::min(1.0f, confidence + frame / TrustSeconds);
    } else {
        confidence = std::max(0.0f, confidence - frame / ForgetSeconds);
    }
    last_draws.swap(draws);
    draws.clear();
}

} // namespace Vulkan
