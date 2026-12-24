// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's own list of point lights, read from its memory (docs/RT_SHADOWS.md,
// "Lamps the game has not drawn"). The game draws a lamp only while its light reaches the
// picture, but it holds every light of the loaded maps and effects as an object, drawn or
// not: the placed lights of the map's files, item glows, fires. The renderer's light manager
// keeps them in one array.
//
// The game dims an effect's light to nothing and then removes it as the player walks away (an
// item's glow, from about 22 m). Such a light is remembered here where it stood, without
// power, until the game makes it again or the camera comes near and the game does not.

#pragma once

#include <array>
#include <chrono>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class RtGameLights {
public:
    struct Light {
        u64 address = 0;                 ///< the game object's address, used as its identity
        std::array<float, 3> position{}; ///< world
        float radius = 0.0f;             ///< where the game ends its light
        /// In the lamp records' units: the square of the object's colour, times its power and
        /// its current pulse. Black for a remembered light.
        std::array<float, 3> colour{};
        std::array<float, 3> specular{};
        /// The colour divided by its strongest channel, also for a light without power; black
        /// if the object has no colour.
        std::array<float, 3> hue{};
        /// The pulse scales the colours, between `pulse_low` and `pulse_high` and back over
        /// about `pulse_period` seconds (an item's glow: 0.5 to 1 over 1.25 to 2.5 s). 1 for a
        /// light that does not pulse. A remembered light's pulse carries on from where it was.
        float pulse = 1.0f, pulse_low = 1.0f, pulse_high = 1.0f, pulse_period = 0.0f;
        float pulse_clock = 0.0f; ///< s into the period
        /// The highlight's power over the light's, from when it last had power.
        float highlight_share = 0.5f;
        float power_most = 0.0f; ///< the most power the object has had
        /// The game dimmed it to nothing and removed it far from the camera; it is remembered.
        bool faded = false;
        /// Remembered from the map's files (an item's spot), not from an object: its place
        /// is the item's, within SpotSlack of where the game puts the glow.
        bool spot = false;
        u32 spot_map = 0; ///< spot: the map (AA * 100 + BB)
        u32 near_reads = 0; ///< faded: reads in a row with the camera near and no object
        /// Reads in a row that found it, and whether it has stayed where it was first found.
        u32 age = 0;
        bool still = true;
        std::array<float, 3> first_position{};
        /// The object's own colour (0-1) and power, for the log.
        std::array<float, 4> diffuse_raw{}, specular_raw{};
    };
    /// A light counts as dimmed to nothing under this share of the most power it has had.
    static constexpr float FadedShare = 0.05f;
    /// A remembered light with the camera within NearMetres for NearReads reads, and no
    /// object of the game's there, is gone (the game makes an effect's light again well
    /// before that: an item's glow is at full power from about 13 m).
    static constexpr float NearMetres = 12.0f;
    static constexpr u32 NearReads = 60;
    /// A light is remembered only once it has stayed put this many reads (no flash).
    static constexpr u32 SettledReads = 30;
    static constexpr size_t MostRemembered = 512;
    /// An item's glow, as the game makes it: 1.5 m, pale yellow, power 2.4 with a highlight
    /// of half that, pulsing between 0.5 and 1 over 1.25 to 2.5 s, about 0.45 m over the
    /// item's part. Every item of the loaded maps is remembered as one from the start (the
    /// game makes an item's light only within about 22 m), unless it was found taken.
    static constexpr float SpotSlack = 1.0f;
    struct Spot {
        u32 map = 0; ///< AA * 100 + BB
        std::array<float, 3> position{};
    };
    /// The items of the loaded maps (all of them, at each change of the maps).
    void SetSpots(std::vector<Spot> spots);

    /// Once a frame. Returns false if the list could not be read (not this game build, or the
    /// game was changing it); the last list then stays.
    bool Read(const std::array<float, 3>& camera);
    [[nodiscard]] const std::vector<Light>& Lights() const noexcept {
        return lights;
    }
    /// Lights of other kinds in the game's list (spot lights and such), for the log.
    [[nodiscard]] u32 Others() const noexcept {
        return others;
    }
    [[nodiscard]] u64 Failures() const noexcept {
        return failures;
    }
    /// The light within `within` metres of `position`, nearest first; null: none.
    [[nodiscard]] const Light* Near(const std::array<float, 3>& position,
                                    float within = 0.3f) const;

private:
    /// Remembers the spots not yet in the list and not found taken.
    void AddSpots();
    void LoadTaken();
    void SaveTaken() const;

    std::vector<Light> lights;
    std::vector<Spot> spots;
    /// Items found taken: the camera came near their spot and the game made no light. Kept
    /// in rt_items_taken.txt next to the settings; an entry goes when the game does make a
    /// light there (another save).
    std::vector<Spot> taken;
    bool taken_loaded = false;
    u32 others = 0;
    u64 failures = 0;
    u32 map_loads = 0;
    bool reported_read = false, reported_failed = false;
    std::chrono::steady_clock::time_point last_read{};
};

} // namespace Vulkan
