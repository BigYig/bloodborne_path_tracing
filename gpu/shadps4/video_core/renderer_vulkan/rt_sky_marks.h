// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: sky marks (docs/RT_SHADOWS.md, "Sky marks"). Path tracing's sky light takes its colour
// and pattern by direction from the sky the game draws (the sky map), at one level calibrated in
// the Hunter's Dream (RtBounce::SkyLight times Sky light). A mark overrides these for an area: a
// colour in place of the game's (for the sky light only; the reflected sky keeps the drawn
// colour), a brightness (times Sky light), and gains from the horizon up to straight overhead
// (for both the sky light and the reflected sky; the game's sky is nearly even by height).
// The marks are the sky records in the per-area store (RtAreaSettings, rt_areas.txt), one per
// area, time of day and game vector, picked as sun marks are (RtSunMarks) but from the area's
// own only: this time of day's, else the area's for every time of day. The menu edits this time
// of day's mark live and saves when a slider is let go. CPU only.
#pragma once

#include <array>

#include "common/types.h"
#include "video_core/renderer_vulkan/rt_area_settings.h"

namespace Vulkan {

class RtSkyMarks {
public:
    using Sky = RtAreaSettings::Sky;
    using Mark = RtAreaSettings::SkyMark;

    explicit RtSkyMarks(RtAreaSettings& store);

    /// Once a frame before path tracing: the area (0: unknown), its time of day
    /// (RtGeometryCache::MapTime), the game's vector toward the sun and the game's sky colour
    /// (RtBounce::GameSkyColour, brightest channel 1). Handles the menu's request (BbSettings
    /// rt_sky_action), publishes the state for the menu and returns the sky path tracing uses:
    /// the area's mark, else the game's.
    Sky Apply(u32 map, int map_time, const std::array<float, 3>& game,
              const std::array<float, 3>& game_colour);

private:
    /// The largest brightness and gains a mark may give.
    static constexpr float MaxGain = 4.0f;
    /// The record's mark for the game's vector.
    static Mark* In(RtAreaSettings::Area* record, const std::array<float, 2>& game);
    /// The area's mark for the game's vector: this time of day's, else the area's for every
    /// time of day.
    Mark* Find(const std::array<float, 2>& game);
    /// A line when the sky in use changes (another area, time of day, a mark saved or removed).
    void LogChange(const std::array<float, 2>& game, const Mark* mark);
    static void Clamp(Sky& sky);
    size_t Count() const;

    RtAreaSettings& store;
    u32 area = 0; ///< the last area known
    int time = RtAreaSettings::AnyTime; ///< its time of day
    u32 logged_area = ~0u;
    int logged_time = RtAreaSettings::AnyTime;
    std::array<float, 2> logged_game{1000.0f, 0.0f};
    bool logged_marked = false;
    int log_lines = 0;
};

} // namespace Vulkan
