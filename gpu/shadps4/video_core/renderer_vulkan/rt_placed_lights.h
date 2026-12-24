// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the point lights the loaded maps' light files (.btl) place (docs/RT_SHADOWS.md,
// "Floating lights"). Path tracing's lamps come from the game's light draws. This tells which
// of them are the map's placed lights (most without a lamp mesh: fill lights) and which are
// not (an effect's light: flames, sparks), for the lamp life log and the menu's lamp markers,
// and which of the placed ones are fill lights (docs/RT_SHADOWS.md, "Fill lights").

#pragma once

#include <array>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/rt_map_files.h"

namespace Vulkan {

class RtPlacedLights {
public:
    /// A placed light is a fixture's when an effect of the map's files (a flame, a lantern's
    /// glow) hangs within FixtureNear metres of it and its colour is warm: red over blue by
    /// WarmRatio (the fill lights are moonlight blue, or stand in the open). The rest are fill
    /// lights.
    static constexpr float FixtureNear = 1.5f;
    static constexpr float WarmRatio = 1.21f;

    /// Once a frame: follows the loaded maps and the light files the game opened
    /// (runtime_loaded_maps, runtime_loaded_lights). A map holds up to four near-identical
    /// variants for its states; until the game has opened one of a map's, all of them are
    /// read (the same light kept once). The files are small and are read here, on a change.
    /// The lights are moved to the world by the map's offset.
    void Pump();

    struct Light {
        RtMapFiles::Light light;
        std::string file; ///< "m24_01_00_00_0000"
        bool fill = false; ///< by the rule (Classify)
    };
    /// Sorts the lights into fill lights and fixtures' by the rule. `effect_near`: whether an
    /// effect of the map's files hangs within a distance of a place. Call when the lights
    /// (Version) or the effects' spots changed. Returns the count of fill lights.
    u32 Classify(const std::function<bool(const std::array<float, 3>&, float)>& effect_near);
    /// The nearest placed point light within `within` metres of `position` (the game draws a
    /// placed light at its file's position, radius and colour), else -1.
    [[nodiscard]] int Near(const std::array<float, 3>& position, float within = 0.3f) const;
    [[nodiscard]] const Light& At(int index) const {
        return lights[size_t(index)];
    }
    /// Changes whenever the table does (callers cache their lookups by it).
    [[nodiscard]] u32 Version() const noexcept {
        return version;
    }
    [[nodiscard]] size_t Size() const noexcept {
        return lights.size();
    }

private:
    /// Where the map's own file (MSB) places the map: a light file holds its lights relative
    /// to that (the Hunter's Nightmare: -500 1500 -500). Read once a map.
    const std::array<float, 3>& MapOffset(const std::string& map);

    std::vector<std::string> files; ///< as read; "mAA_BB_CC_DD_*": every variant
    std::map<std::string, std::array<float, 3>> offsets; ///< by map, "m34_00_00_00"
    std::vector<Light> lights;
    u32 version = 0;
};

} // namespace Vulkan
