// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace Vulkan::Rt {

// Bounds for the marked instances actually emitted into the TLAS. Each screen tile says a
// primary ray through it could hit one of these instances.
class GlassCoverage {
public:
    static constexpr int Columns = 32;
    static constexpr int Rows = 16;
    using Tiles = std::array<uint32_t, Rows>;
    using Point = std::array<float, 3>;

    void Clear() {
        bounds.clear();
        marked_instances = glass_mask_instances = 0;
        uncertain = false;
    }

    void AddMarkedInstance(bool glass_mask, bool bounded, const Point& min, const Point& max) {
        ++marked_instances;
        glass_mask_instances += glass_mask;
        for (int k = 0; k < 3; ++k) {
            bounded &= std::isfinite(min[k]) && std::isfinite(max[k]) && min[k] <= max[k];
        }
        if (bounded) {
            bounds.push_back({min, max});
        } else {
            SetUncertain();
        }
    }

    void SetUncertain() {
        uncertain = true;
    }

    [[nodiscard]] bool Empty() const { return !uncertain && marked_instances == 0; }
    [[nodiscard]] uint32_t MarkedInstances() const { return marked_instances; }
    [[nodiscard]] uint32_t MaskGlassInstances() const { return glass_mask_instances; }

    [[nodiscard]] static Tiles Full() {
        Tiles tiles;
        tiles.fill(UINT32_MAX);
        return tiles;
    }

    [[nodiscard]] Tiles Project(const std::array<float, 12>& view,
                                const std::array<float, 4>& proj,
                                const std::array<float, 2>& size,
                                const std::array<float, 2>& jitter) const {
        Tiles tiles{};
        if (uncertain) {
            return Full();
        }
        if (bounds.empty()) {
            return tiles;
        }
        const auto finite = [](const auto& values) {
            return std::ranges::all_of(values, [](float x) { return std::isfinite(x); });
        };
        if (!finite(view) || !finite(proj) || !finite(size) || !finite(jitter) ||
            size[0] < 1.0f || size[1] < 1.0f || proj[0] == 0.0f || proj[1] == 0.0f ||
            proj[3] == 0.0f) {
            return Full();
        }

        constexpr double Near = 1e-4;
        constexpr double PixelPad = 2.0;
        constexpr int tile_counts[2]{Columns, Rows};
        const double z_sign = proj[3] > 0.0f ? -1.0 : 1.0;
        const double inf = std::numeric_limits<double>::infinity();
        for (const auto& box : bounds) {
            std::array<double, 2> lo{inf, inf}, hi{-inf, -inf};
            double closest = inf, farthest = -inf;
            for (unsigned corner = 0; corner < 8; ++corner) {
                std::array<double, 3> p{};
                for (int k = 0; k < 3; ++k) {
                    // Expand in world space to absorb float error in the shader's inverse view.
                    const bool upper = (corner & (1u << k)) != 0;
                    const double value = upper ? box.max[k] : box.min[k];
                    const double pad = 0.01 + 1e-5 * std::abs(value);
                    p[k] = value + (upper ? pad : -pad);
                }
                const auto row = [&](int r) {
                    return (view[r] * p[0] + view[r + 1] * p[1] + view[r + 2] * p[2]) +
                           view[r + 3];
                };
                const double z = row(8);
                const double depth = z_sign * z;
                closest = std::min(closest, depth);
                farthest = std::max(farthest, depth);
                if (depth <= Near) {
                    continue;
                }
                // Invert ViewFromDepth, including its Y flip and pixel-space jitter.
                const std::array<double, 2> pixels{
                    (0.5 + 0.5 * row(0) * proj[0] / z) * size[0] + jitter[0],
                    (0.5 - 0.5 * row(4) * proj[1] / z) * size[1] + jitter[1],
                };
                for (int k = 0; k < 2; ++k) {
                    lo[k] = std::min(lo[k], pixels[k]);
                    hi[k] = std::max(hi[k], pixels[k]);
                }
            }
            if (farthest < -Near) {
                continue;
            }
            // Only boxes entirely in front of the eye have finite projected corner bounds.
            if (closest <= Near) {
                return Full();
            }
            if (hi[0] + PixelPad < 0 || lo[0] - PixelPad > size[0] ||
                hi[1] + PixelPad < 0 || lo[1] - PixelPad > size[1]) {
                continue;
            }
            std::array<int, 2> first{}, last{};
            for (int k = 0; k < 2; ++k) {
                const auto tile = [&](double pixel) {
                    const double grid = pixel * tile_counts[k] / size[k];
                    return int(std::clamp(grid, 0.0, double(tile_counts[k] - 1)));
                };
                first[k] = tile(lo[k] - PixelPad);
                last[k] = tile(hi[k] + PixelPad);
            }
            const uint32_t x_mask = (UINT32_MAX << first[0]) & (UINT32_MAX >> (31 - last[0]));
            for (int y = first[1]; y <= last[1]; ++y) {
                tiles[y] |= x_mask;
            }
        }
        return tiles;
    }

private:
    struct Box {
        Point min, max;
    };
    std::vector<Box> bounds;
    uint32_t marked_instances = 0;
    uint32_t glass_mask_instances = 0;
    bool uncertain = false;
};

} // namespace Vulkan::Rt
