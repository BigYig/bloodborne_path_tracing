// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the settings kept per game area (docs/RT_SHADOWS.md, "Per-area settings"). One file,
// rt_areas.txt next to the settings, has a section per area (the map as AA*100+BB, see
// RtGeometryCache::Map) and one per area and time of day (the light set the game opened for
// the map, see RtGeometryCache::MapTime). A record holds what the in-game menu set: path
// tracing's sun (RtSunMarks) and the light from the sky (RtSkyMarks), both per light vector
// of the game, the volumetric fog's look (RtAreaFog) and the lights placed in the area
// (RtAreaLights). Whatever a record leaves out takes the default, so the file lists only what
// differs. The menu saves to the area's time of day; the area's own record serves every time
// of day there and holds its lights. The editors own the rules; this class owns the records
// and the file. CPU only.
#pragma once

#include <array>
#include <filesystem>
#include <string>
#include <vector>

#include "bbport_settings.h"
#include "common/types.h"

namespace Vulkan {

class RtAreaSettings {
public:
    /// Two of the game's light vectors within this angle (degrees) count as the same.
    static constexpr float SameGame = 2.0f;
    /// Area::time of the area's own record, which serves every time of day there.
    static constexpr int AnyTime = -1;

    /// Path tracing's sun while the game lights the area from `game_*` (degrees; azimuth around
    /// +y from +x toward +z).
    struct SunMark {
        float game_azimuth = 0.0f, game_elevation = 0.0f;
        float azimuth = 0.0f, elevation = 0.0f; ///< the sun's direction (if positioned, as saved)
        float size = -1.0f;       ///< the disc's angular diameter (degrees); -1: not given
        float brightness = -1.0f; ///< times the game's sun light; -1: not given
        bool positioned = false; ///< the disc's place in the world is known
        std::array<float, 3> position{}; ///< where the game draws the disc (world)
        float radius = -1.0f;            ///< the disc's radius there (metres); -1: not given
        /// The spots the disc was marked from: the camera position and its unit aim at the
        /// disc. Two or more far enough apart place the disc in the world. They accumulate
        /// across saves, so each further spot refines the position.
        struct Reading {
            std::array<float, 3> origin{}, direction{};
        };
        std::vector<Reading> readings;
    };
    /// Values for what a sun mark leaves out and for a time of day without a mark. Only area
    /// 0's are read. -1: not given.
    struct SunDefaults {
        float size = -1.0f;
        float brightness = -1.0f;
    };
    /// The light from the sky.
    struct Sky {
        std::array<float, 3> colour{1.0f, 1.0f, 1.0f}; ///< brightest channel 1 is the game's level
        bool colour_set = false; ///< false: the colour of the sky the game draws
        float brightness = 1.0f; ///< scales the Sky light setting
        float horizon = 1.0f, overhead = 1.0f; ///< gains from the horizon up to overhead
    };
    struct SkyMark {
        float game_azimuth = 0.0f, game_elevation = 0.0f;
        Sky sky;
    };
    /// The volumetric fog's look. `own` has a BbSettings::FogLook::Bit for each key the area
    /// sets; the values of the other keys are unused.
    struct Fog {
        BbSettings::FogLook::Values values{};
        BbSettings::FogLook::Mask own = 0;
    };
    /// A beam's spread bounds (degrees: its half angle).
    static constexpr float BeamSpreadMax = 20.0f;
    /// Keep the tilted direction on the emitting side of the panel.
    static constexpr float BeamTiltMax = 89.0f;

    /// A light placed from the menu (RtAreaLights; docs/RT_SHADOWS.md, "Lights per area").
    /// Area 0's lights serve every area.
    struct Light {
        int id = 0; ///< the menu's handle; per run, not saved, kept across Reload
        /// A long distance light: a key light for far geometry. It is not kept with a mesh
        /// and takes a lamp table slot before the other lights.
        bool distant = false;
        std::array<float, 3> position{}; ///< the clicked point it was placed at; also picks it
        std::array<float, 3> offset{};   ///< the menu's offset (m); it shines at position + offset
        float intensity = 1.0f;
        float reach = 2.0f; ///< m
        std::array<float, 3> colour{1.0f, 0.56f, 0.36f};
        /// An area light (docs/RT_SHADOWS.md, "Area lights"): a lit rectangle of width x height
        /// (m) centred where the light shines, its lit face toward `facing` (world space,
        /// normalised on use). It lights only the side it faces. When false, a point light.
        bool panel = false;
        float width = 1.0f, height = 1.0f;
        std::array<float, 3> facing{0.0f, 0.0f, 1.0f};
        /// Rotation about `facing` in degrees, -180..180. At 0 the width runs level.
        float turn = 0.0f;
        /// A beam (docs/RT_SHADOWS.md, "Placed beams"; needs `panel`): the rectangle shines as
        /// a window light's glass does, within `spread` degrees (the half angle) of its beam
        /// direction, up to `reach` from it. It takes a window light's slot, not a lamp's.
        bool beam = false;
        float spread = 1.0f;
        /// Degrees down from `facing` in the vertical plane. The rectangle keeps its orientation.
        float beam_tilt = 0.0f;
        /// For a light that is not distant: the mesh it is kept with
        /// (RtMeshMarks::PlacementKey, "at ..."). The light comes and goes with that mesh.
        std::string mesh;
    };
    struct Area {
        u32 map = 0;
        /// The time of day the record is for: the number of the light set the game opened for
        /// the map. Numbering is per map (Central Yharnam: 0 in the evening, 2 at night).
        /// AnyTime is the area's own record, the only one that keeps lights.
        int time = AnyTime;
        SunDefaults sun_defaults;
        std::vector<SunMark> suns;
        std::vector<SkyMark> skies;
        Fog fog;
        std::vector<Light> lights;
        [[nodiscard]] bool Empty() const noexcept {
            return suns.empty() && skies.empty() && lights.empty() && fog.own == 0 &&
                   sun_defaults.size < 0.0f && sun_defaults.brightness < 0.0f;
        }
    };

    /// Reads the file. Without one, imports the older rt_sun_marks.txt and rt_sky_marks.txt
    /// (left in place) and writes the new file from them.
    RtAreaSettings();

    [[nodiscard]] Area* Find(u32 map, int time = AnyTime) noexcept;
    /// Returns the record, creating it if missing (which invalidates pointers into `Areas`).
    Area& Ensure(u32 map, int time = AnyTime);
    /// "area 2401, time of day 0", "area 2401" for AnyTime.
    [[nodiscard]] static std::string Name(u32 map, int time);
    [[nodiscard]] std::vector<Area>& Areas() noexcept {
        return areas;
    }
    /// Writes the file, sorted by map and time of day, without the empty records. Returns
    /// false if it could not be written.
    bool Save();
    /// Reads the file again, dropping unsaved changes. The lights keep their ids.
    void Reload();
    /// An id for a new light.
    [[nodiscard]] int NewLightId() noexcept {
        return next_light_id++;
    }
    /// Changes whenever lights are added, removed or moved between areas (when the file is
    /// read, or by the editor's TouchLights), so callers can cache lookups by it. A change to
    /// a light's values does not count.
    [[nodiscard]] u32 LightsVersion() const noexcept {
        return lights_version;
    }
    void TouchLights() noexcept {
        ++lights_version;
    }
    [[nodiscard]] static bool SameVector(float azimuth_a, float elevation_a, float azimuth_b,
                                         float elevation_b) noexcept;
    /// The directory of the settings file (BB_CONFIG), where the mark files live.
    [[nodiscard]] static std::filesystem::path SettingsDirectory();

private:
    void Load();
    void ImportSunMarks(const std::filesystem::path& path);
    void ImportSkyMarks(const std::filesystem::path& path);

    std::vector<Area> areas;
    int next_light_id = 0;
    u32 lights_version = 0;
};

} // namespace Vulkan
