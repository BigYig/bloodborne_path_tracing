// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the picked mesh shown in the scene (menu Path tracing > Mesh marks). While the menu
// is open RtFoliage draws a mask of the picked mesh's pixels; the overlay tints the picture
// with it.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace BbMeshHighlight {

struct Shared {
    /// Set by the overlay: the menu is open, so the mask is wanted.
    std::atomic<bool> menu_open{false};
    /// Set by RtFoliage. `view` is the mask as the overlay draws it: a VkImageView, white with
    /// the mask in its alpha, layout General (0: none yet). u_max/v_max are the share of it the
    /// scene covers, shift_u/v the shift (in shares of the frame) that removes this frame's
    /// jitter, and drawn_ms when it was last drawn (NowMs).
    std::atomic<std::uint64_t> view{0};
    std::atomic<float> u_max{0.0f}, v_max{0.0f}, shift_u{0.0f}, shift_v{0.0f};
    std::atomic<std::int64_t> drawn_ms{0};
};

inline Shared& Get() {
    static Shared shared;
    return shared;
}

inline std::int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Whether the mask was drawn lately enough to show (not left over from before a pause).
inline bool Fresh() {
    const std::int64_t drawn = Get().drawn_ms;
    return drawn != 0 && NowMs() - drawn < 250;
}

} // namespace BbMeshHighlight
