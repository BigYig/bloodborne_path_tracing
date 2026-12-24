// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace Vulkan::Rt {

// The game uses these shaders for panes drawn after lighting. The picker accepts
// complete triangles at any mesh size so it can also select unfamiliar panes.
constexpr uint32_t ForwardPaneVS = 0xc6cdba2bu, ForwardPanePS = 0x6720ae0du;

constexpr bool IsForwardPane(uint64_t vs, uint64_t ps, uint32_t index_count) {
    return uint32_t(vs) == ForwardPaneVS && uint32_t(ps) == ForwardPanePS &&
           index_count != 0 && index_count % 3 == 0;
}

// Only the picker sees an unmarked pane. A tinted window also takes part in the usual
// window lighting rays, while admitted glass already has its own selectable mask.
constexpr uint32_t ForwardPaneMask(bool glass, bool tinted) {
    return glass ? 0x20u : 0x40u | (tinted ? 0x1u : 0u);
}

} // namespace Vulkan::Rt
