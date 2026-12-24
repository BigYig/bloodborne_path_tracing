// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the long distance lights of the area the player is in, for the menu's list (Path
// tracing > Placed lights; docs/RT_SHADOWS.md, "Lights per area"). RtAreaLights writes them every
// traced frame; the menu lists them, and a click on one selects it (BbSettings rt_pin_pick).

#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

namespace BbAreaLights {

struct Item {
    int id = -1;             ///< the light's menu id (RtAreaSettings::Light::id)
    std::uint32_t area = 0;  ///< the area it is kept for (0: every area)
    float position[3]{};     ///< where it shines from (world m)
    float intensity = 0.0f, reach = 0.0f;
    float colour[3]{};
    bool panel = false;              ///< an area light (a lit rectangle), width x height m
    bool beam = false;               ///< panel: a beam (it shines as a window light does)
    float width = 0.0f, height = 0.0f;
};

struct Shared {
    std::mutex mutex;
    std::vector<Item> distant;
};

inline Shared& Get() {
    static Shared shared;
    return shared;
}

} // namespace BbAreaLights
