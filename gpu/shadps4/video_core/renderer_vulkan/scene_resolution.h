// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace Vulkan::SceneResolution {
struct Size {
    uint32_t width = 1920, height = 1080;
    bool operator==(const Size&) const = default;
};
inline Size ForPreset(int preset, Size output = {}) {
    // Even dimensions for half-resolution effects; match the preset labels exactly.
    constexpr std::array<double, 5> scales{1.0, 1.5, 1.7, 2.0, 3.0};
    const double scale = scales[std::clamp(preset, 0, 4)];
    return {uint32_t(std::max(1l, std::lround(output.width / scale / 2)) * 2),
            uint32_t(std::max(1l, std::lround(output.height / scale / 2)) * 2)};
}
/// The size the game renders at. This is 1920x1080, or the size its startup patch gave it for a
/// larger output (BB_GUEST_RES, run.py). The UI keeps its 1920x1080 coordinates either way.
inline Size Guest() {
    static const Size size = [] {
        Size guest;
        unsigned w = 0, h = 0;
        const char* env = std::getenv("BB_GUEST_RES");
        if (env && std::sscanf(env, "%ux%u", &w, &h) == 2 && w && h) {
            guest = {w, h};
        }
        return guest;
    }();
    return size;
}
/// PushData::scene_size for a pass drawn at `size` instead of the guest's size. Each axis
/// holds, in eighths of a pixel and 16 bits, the size a 1920x1080 picture has at that scale.
/// The shaders multiply their pixel coordinates by 1920 * 8 divided by it. Exact for
/// 1920x1080, 2560x1440 and 3840x2160 guests.
constexpr uint32_t PackScale(Size size, Size guest) {
    return (size.width * 8 * 1920 / guest.width) | (size.height * 8 * 1080 / guest.height) << 16;
}
static_assert(PackScale({1280, 720}, {}) == (1280u * 8u | (720u * 8u) << 16));
static_assert(PackScale({1706, 960}, {2560, 1440}) == (1706u * 6u | (960u * 6u) << 16));
constexpr uint32_t Pack(Size size) { return size.width | (size.height << 16); }
constexpr Size Unpack(uint32_t packed) {
    return packed ? Size{packed & 65535u, packed >> 16} : Size{};
}
// A proxy and the guest-size image hold the same logical surface. Native shader reads
// need a resolve after proxy writes; native writes invalidate the cached proxy.
struct Coherence {
    bool valid = false, dirty = false;
    void ProxyWrite() { valid = dirty = true; }
    void CopiedToProxy() { valid = true; dirty = false; }
    void Resolved() { dirty = false; }
    void NativeWrite() { valid = dirty = false; }
};
} // namespace Vulkan::SceneResolution
