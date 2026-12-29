// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace Vulkan::Rt::LampGrid {

inline constexpr uint32_t Bins = 128;
inline constexpr uint32_t Words = 8;

struct Grid {
    std::array<float, 4> origin;
    std::array<std::array<uint32_t, Words>, 3 * Bins> masks;
};
static_assert(offsetof(Grid, masks) == 16);
static_assert(sizeof(Grid) == 12304);

inline Grid Build(const std::array<float, 3>& camera, const float* lights, const float* shapes,
                  uint32_t count, uint32_t mode, float dark_k = 0.0f) {
    Grid grid{};
    if (mode == 0 || mode > 2 || count > 32 * Words || (count != 0 && (!lights || !shapes))) {
        return grid;
    }

    // A unit bin is meaningful only where float coordinates can resolve individual metres.
    constexpr float WorldLimit = 1.0e7f;
    const auto usable = [](float x) { return std::abs(x) <= WorldLimit; };
    if (!std::all_of(camera.begin(), camera.end(), usable)) {
        return grid;
    }
    for (uint32_t axis = 0; axis < 3; ++axis) {
        grid.origin[axis] = std::floor(camera[axis]) - float(Bins / 2);
    }
    grid.origin[3] = float(mode);

    // The edge bins include all points beyond the grid. Clamp before converting to an index.
    const auto bin = [](double relative) {
        return uint32_t(std::clamp(std::floor(relative), 0.0, double(Bins - 1)));
    };
    const auto valid_k = [](float k) {
        return k >= std::numeric_limits<float>::min() && std::isfinite(k);
    };
    for (uint32_t i = 0; i < count; ++i) {
        const float* light = lights + 12 * i;
        // Only the renderer's explicit dark marker can remove a slot before reach testing.
        if (light[3] == dark_k && valid_k(dark_k) && light[4] == 0.0f && light[5] == 0.0f &&
            light[6] == 0.0f && light[8] == 0.0f && light[9] == 0.0f && light[10] == 0.0f) {
            continue;
        }
        const float* shape = shapes + 12 * i;
        std::array<double, 3> reach{};
        const bool panel = shape[3] > 0.0f;
        const bool ball = shape[7] > 0.0f;
        bool bounded = std::all_of(light, light + 3, usable) && valid_k(light[3]) &&
                       std::all_of(shape, shape + 11, usable) && shape[3] >= 0.0f &&
                       shape[7] >= 0.0f && (!panel || valid_k(shape[3]));
        if (bounded) {
            const double radius = 1.0 / std::sqrt(double(light[3]));
            const double panel_radius = panel ? 1.0 / std::sqrt(double(shape[3])) : 0.0;
            for (uint32_t axis = 0; axis < 3; ++axis) {
                // A shape samples from displaced points. Keep the slot's own reach as well.
                reach[axis] = radius;
                if (ball) {
                    reach[axis] += std::max(0.001, std::abs(double(shape[4 + axis])));
                }
                if (panel) {
                    const double panel_extent = panel_radius + std::abs(double(shape[4 + axis])) +
                                                std::abs(double(shape[8 + axis])) +
                                                0.01 * std::max(1.0, std::abs(double(shape[axis])));
                    reach[axis] = std::max(reach[axis], panel_extent);
                }
                bounded &= reach[axis] <= WorldLimit;
            }
        }

        const uint32_t word = i / 32;
        const uint32_t bit = uint32_t{1} << (i % 32);
        for (uint32_t axis = 0; axis < 3; ++axis) {
            uint32_t first = 0;
            uint32_t last = Bins - 1;
            if (bounded) {
                const double centre = double(light[axis]) - grid.origin[axis];
                // Allow for float rounding in sampled points, reach tests and bin lookup.
                const double scale = std::abs(double(light[axis])) +
                                     std::abs(double(grid.origin[axis])) + reach[axis];
                const double padding = 0.001 + 8.0 * std::numeric_limits<float>::epsilon() * scale;
                first = bin(centre - reach[axis] - padding);
                last = bin(centre + reach[axis] + padding);
            }
            // Mark the two ends, then sweep once to fill every covered bin.
            grid.masks[axis * Bins + first][word] ^= bit;
            if (last + 1 < Bins) {
                grid.masks[axis * Bins + last + 1][word] ^= bit;
            }
        }
    }
    for (uint32_t axis = 0; axis < 3; ++axis) {
        for (uint32_t b = 1; b < Bins; ++b) {
            for (uint32_t word = 0; word < Words; ++word) {
                grid.masks[axis * Bins + b][word] ^= grid.masks[axis * Bins + b - 1][word];
            }
        }
    }
    return grid;
}

} // namespace Vulkan::Rt::LampGrid
