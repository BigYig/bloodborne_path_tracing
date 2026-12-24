// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: sun marks (docs/RT_SHADOWS.md, "Sun marks"). The game's light vector (floats 80-82 of
// the G-buffer constants, its shadow maps' direction) is not where its sky draws the sun; the two
// can differ by tens of degrees. The disc is also drawn in the world, a few hundred metres out,
// not at infinity, so it moves on screen while walking and a mark stores its world position
// when it can. The mark is dragged onto the disc and saved; each save's spot (camera and aim)
// joins the mark's stored spots. Once two or more lie far enough apart, Save places the point on
// the newest aim, as far out as the other aims say, and path tracing lights from the camera
// toward it every frame. Save never moves the circle: hand aims disagree by a degree or so, and
// a point fitted to all of them would slide off the latest aim. A one-spot mark keeps a fixed
// direction, right only near where it was dragged.
//
// The marks are the sun records in the per-area store (RtAreaSettings, rt_areas.txt), one per
// game vector, area and time of day. The game's vector picks the mark: this area and time of
// day's (RtGeometryCache::Map, MapTime) first, then the area's for every time of day, then any
// other area's. A change is always kept for this area and time of day; another record's mark is
// copied, never edited. A mark may give the disc's angular size: shadow rays sample the whole
// disc, so a sun half behind a roof lights by half. A positioned mark keeps a radius in metres,
// so the disc grows as the camera nears. A mark may also scale the sun's light (times the
// game's), which needs no dragged direction. Size and brightness a mark does not give, and a
// time of day without a mark, take the defaults from the store's area 0. CPU only.
#pragma once

#include <array>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/rt_area_settings.h"

namespace Vulkan {

class RtSunMarks {
public:
    using Mark = RtAreaSettings::SunMark;
    using Reading = Mark::Reading;

    struct Sun {
        std::array<float, 3> direction; ///< toward the sun (world)
        float size;                     ///< the disc's angular diameter (degrees)
        float brightness;               ///< times the game's sun light
    };

    explicit RtSunMarks(RtAreaSettings& store);

    /// Once a frame before path tracing: the area (0: unknown), its time of day
    /// (RtGeometryCache::MapTime), the game's vector toward the sun, the menu pointer's
    /// direction (world, unit) and the camera's position (world). Handles the menu's request
    /// (BbSettings rt_sun_action), publishes the state for the menu and returns the sun path
    /// tracing lights from: the mark for the game's vector, else Unmarked.
    Sun Apply(u32 map, int map_time, const std::array<float, 3>& game,
              const std::array<float, 3>& view, const std::array<float, 3>& eye);

    /// The sun from `direction` with the defaults' size and brightness.
    [[nodiscard]] Sun Unmarked(const std::array<float, 3>& direction);

    /// Azimuth (around +y, from +x toward +z, as the sky map's columns) and elevation, degrees.
    static std::array<float, 2> Angles(const std::array<float, 3>& direction);
    static std::array<float, 3> Direction(float azimuth, float elevation);

private:
    /// A mark and the area it belongs to.
    struct Found {
        RtAreaSettings::Area* area = nullptr;
        Mark* mark = nullptr;
        explicit operator bool() const noexcept {
            return mark != nullptr;
        }
    };
    /// The sun's defaults while area 0 gives none: about the real moon's size (degrees, sharp
    /// shadows) and the game's own light.
    static constexpr float BuiltInSize = 0.5f;
    static constexpr float BuiltInBrightness = 1.0f;
    /// The largest disc a mark may give (degrees), and the brightest sun.
    static constexpr float MaxSize = 20.0f;
    static constexpr float MaxBrightness = 4.0f;
    /// A reading this far from the last one (metres) is a new spot; a nearer one re-aims it.
    static constexpr float SpotApart = 5.0f;
    /// Readings' spots must span at least this (metres) to place the disc.
    static constexpr float MinBaseline = 10.0f;
    /// The other aims may pass the placed disc this far off on average (degrees).
    static constexpr float MaxMiss = 3.0f;
    /// The drift log prints when an angle moves this far (degrees), up to this many lines.
    static constexpr float LogStep = 0.5f;
    static constexpr int MaxLogLines = 300;
    /// The mark for the game's vector: this area and time of day's, else the area's for every
    /// time of day, else any other record's.
    Found Find(const std::array<float, 2>& game);
    /// The mark to change: this area and time of day's own, made from `found` (the mark in use,
    /// if any) when that is another record's. Another area's mark gives its direction, size and
    /// light as they serve here; its place in the world and its spots stay with it.
    Found Own(const Found& found, const std::array<float, 2>& game,
              const std::array<float, 3>& eye);
    /// Whether the record is this area and time of day's.
    [[nodiscard]] bool Here(const RtAreaSettings::Area& record) const noexcept {
        return record.map == area && record.time == time;
    }
    /// Save mark: the session's spots join the mark's, and the disc is placed in the world on
    /// the newest aim if possible, else kept as the aimed direction. Its size stays as seen
    /// from `eye`. Prints what was saved and why.
    void SolveAndSave(const Found& found, const std::array<float, 2>& game,
                      const std::array<float, 3>& eye);
    /// The mark's disc in degrees as seen from `eye` (a positioned mark keeps a radius), -1 when
    /// it gives no size.
    static float DiscSize(const Mark& mark, const std::array<float, 3>& eye);
    /// Copies the size and brightness the mark gives into the defaults (area 0).
    void MakeDefaults(const Mark& mark, const std::array<float, 3>& eye);
    /// The mark's spots with the session's over them (a session aim within SpotApart of a
    /// stored spot re-aims it).
    std::vector<Reading> Spots(const Mark& mark) const;
    /// The point on `aim`'s ray nearest the other spots' rays, `distance` along it; `mean_miss`:
    /// how far off the other aims pass it (degrees). False when the spots span too little, the
    /// rays are parallel, the point is behind a camera or the mean miss reaches MaxMiss.
    static bool Place(const std::vector<Reading>& spots, const Reading& aim,
                      std::array<float, 3>& point, float& distance, float& mean_miss);
    /// Logs a line when the game's vector, the chosen mark or the lit sun moves, to trace the
    /// lit sun drifting off the disc while walking.
    void LogDrift(const std::array<float, 2>& game, const std::array<float, 2>& sun,
                  const Found& found);

    RtAreaSettings& store;
    u32 area = 0;                  ///< the last area known
    int time = RtAreaSettings::AnyTime; ///< its time of day
    std::vector<Reading> readings; ///< the marking session's new aims, one per spot
    bool editing = false; ///< a live edit shows the mark's own direction, not the position's
    std::array<float, 2> logged_game{1000.0f, 0.0f}; ///< the drift log's last printed state
    std::array<float, 2> logged_sun{1000.0f, 0.0f};
    u32 logged_area = 0;
    int logged_time = RtAreaSettings::AnyTime;
    bool logged_marked = false;
    int log_lines = 0;
};

} // namespace Vulkan
