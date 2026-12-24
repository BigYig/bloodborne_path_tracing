// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the volumetric fog per area (docs/RT_SHADOWS.md, "Per-area settings"). The fog's look
// (BbSettings::FogLook: densities, height, wind, lights, colour, where it is, the sprite rules)
// has its defaults in area 0 of the per-area store (RtAreaSettings, rt_areas.txt), with the
// ini's values for the keys area 0 does not set. An area may set any key as its own; the store
// keeps only the keys that differ, per time of day, over the keys the area's own record sets
// for every time of day. The menu's fog sliders show the look in use where the player stands
// and write the moved key for the area's time of day (live, saved when let go), or for the
// defaults before the first area is known. "Make this area's fog the defaults" copies the look
// in use into area 0 and leaves the area's values as they are, so a later change of the
// defaults does not touch it. CPU only.
#pragma once

#include <string>

#include "bbport_settings.h"
#include "common/types.h"
#include "video_core/renderer_vulkan/rt_area_settings.h"

namespace Vulkan {

class RtAreaFog {
public:
    using Values = BbSettings::FogLook::Values;

    explicit RtAreaFog(RtAreaSettings& store);

    /// Once a frame before the fog: the area (0: unknown), its time of day
    /// (RtGeometryCache::MapTime) and the ini's look (the defaults for the keys area 0 does not
    /// set). Handles the menu's request (BbSettings rt_fog_action), publishes the look in use
    /// and the defaults for the menu (rt_fog_area_*, rt_fog_default) and returns the look: the
    /// defaults, the area's keys for every time of day over them, this time of day's on top.
    Values Apply(u32 map, int map_time, const Values& ini);

private:
    /// The area's own keys for the log ("rt_fog_density 0.0075, ...").
    static std::string Describe(const RtAreaSettings::Fog& fog);
    /// The defaults: the ini's look with area 0's own keys over it.
    [[nodiscard]] Values Defaults(const Values& ini) const;
    /// `fog`'s own keys over `look`.
    static void Overlay(Values& look, const RtAreaSettings::Fog& fog);
    /// A line when the fog in use changes (another area or time of day, its keys changed) or
    /// the defaults' own keys do. `own`: this time of day's keys; `shared`: the area's for
    /// every time of day, without those `own` sets.
    void LogChange(const RtAreaSettings::Fog* own, const RtAreaSettings::Fog* shared,
                   const RtAreaSettings::Fog* defaults);

    RtAreaSettings& store;
    u32 area = 0; ///< the last area known
    int time = RtAreaSettings::AnyTime; ///< its time of day
    u32 logged_area = ~0u;
    int logged_time = RtAreaSettings::AnyTime;
    BbSettings::FogLook::Mask logged_own = 0, logged_shared = 0, logged_default_own = ~0ull;
    int log_lines = 0;
};

} // namespace Vulkan
