// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace Vulkan::RtCircularParticles {

constexpr std::uint32_t PixelShader = 0xb6e87124u;

// The light volume wraps each axis in world space. Decode against the window that
// produced the sample, even if the camera has since crossed a cell boundary.
constexpr std::array<std::uint32_t, 3> Cells{96, 32, 96};
constexpr std::array<float, 3> CellCentre(std::uint32_t index,
                                          const std::array<float, 3>& window) {
    std::array<float, 3> point{};
    for (unsigned axis = 0; axis < 3; ++axis) {
        const int size = int(Cells[axis]);
        const int wrapped = int(index % Cells[axis]);
        const int local = (wrapped - int(window[axis]) % size + size) % size;
        point[axis] = window[axis] + float(local) + 0.5f;
        index /= Cells[axis];
    }
    return point;
}

constexpr bool IsDraw(std::uint64_t vs, std::uint64_t ps, bool indexed, bool counted,
                      std::uint32_t command_limit, bool additive_src_alpha_one) {
    return vs == 0x16e3fa9f && ps == PixelShader && !indexed && !counted &&
           command_limit == 1 && additive_src_alpha_one;
}

constexpr bool IsTexture(std::uint64_t address, std::uint32_t width, std::uint32_t height,
                          bool bc7_unorm, std::uint32_t sampled_count, bool has_storage) {
    return address != 0 && width == 64 && height == 64 && bc7_unorm &&
           sampled_count == 1 && !has_storage;
}

} // namespace Vulkan::RtCircularParticles
