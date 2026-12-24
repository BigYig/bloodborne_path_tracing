// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: sprite lights before their fires are drawn (docs/RT_SHADOWS.md, "Sprite lights the
// game has not drawn").
//
// The game draws a fire's sprites only while they are in view (a lantern's glow only within
// about 25 m), so a sprite light starts when its fire is first looked at. The game's files say
// where the fires stand: an effect hangs on a dummy point of a map piece or an object, or on an
// effect event of the map. This class reads those spots for the loaded maps, learns from the
// fires drawn which kinds of spot carry a light source texture, and places a source
// (RtSpriteLights::Place) at the other spots of such a kind near the camera.
#pragma once

#include <array>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/rt_sprite_lights.h"

namespace Vulkan {

class RtSpriteSpots {
public:
    using Point = std::array<float, 3>;

    /// A fire is placed at a spot within PlaceNear metres of the camera, at the PlacedMost
    /// nearest such spots.
    static constexpr float PlaceNear = 60.0f;
    static constexpr std::size_t PlacedMost = 96;
    /// A drawn fire belongs to the nearest spot within AcrossBase + AcrossShare of its width
    /// horizontally, from RiseLow under to RiseHigh over it (flames rise from their spot).
    static constexpr float AcrossBase = 0.1f, AcrossShare = 0.25f;
    static constexpr float RiseLow = -0.5f, RiseHigh = 3.5f;
    /// A kind is trusted once fires were drawn at this many of its spots (a kind with one
    /// spot: at that one), and while no more of its spots were found dark than lit.
    static constexpr u32 Proven = 2;
    /// Rules::strict: a kind is trusted only while at most this share of its judged spots
    /// were found dark.
    static constexpr float DarkShare = 0.05f;
    /// A fire's measures are averaged over this many sightings.
    static constexpr u32 Averaged = 8;
    /// Frames between two rounds of placing.
    static constexpr u32 PlaceEvery = 8;

    /// What a kind of spot carries, learned from the fires drawn. Saved.
    struct Fire {
        /// Index into `kinds`. A kind's name: "piece:<area>:<reference id>" for a map piece's
        /// dummy point (the game picks the effect by the area and that id),
        /// "object:<model>:<reference id>" for an object's, "event:<effect id>" for an effect
        /// event of the map.
        u32 kind = 0;
        RtSpriteLights::Texture texture;
        float rise = 0.0f; ///< the fire's centre over the spot (metres)
        float width = 0.0f, height = 0.0f, size = 0.0f, area = 0.0f, glow = 0.0f;
        u32 seen = 0;     ///< spots a fire was drawn at
        u32 dark = 0;     ///< spots found dark before any fire was drawn there
        u32 measured = 0; ///< sightings in the averages
    };

    RtSpriteSpots();
    ~RtSpriteSpots();

    /// Once a frame: follows the loaded maps (runtime_loaded_maps). A new map's spots are read
    /// on a worker.
    void Pump();
    /// The settings in the menu's Sprite lights block.
    struct Rules {
        bool keep_dark = true; ///< a spot whose saved verdict is dark starts dark
        bool strict = false;   ///< kinds over DarkShare dark are not lit ahead
        bool operator==(const Rules&) const = default;
    };
    /// Once a frame after Pump: learns from the fires drawn and put out, and places sources
    /// for the textures `marked` accepts (a texture and where its fire would stand).
    void Update(RtSpriteLights& lights, const Point& camera,
                const std::function<bool(u64, const Point&)>& marked, const Rules& given);

    struct Counts {
        u32 spots = 0, maps = 0; ///< in the loaded maps
        u32 fires = 0, trusted = 0;
        u32 placed = 0;    ///< sources placed since the last call
        u32 confirmed = 0; ///< spots a fire was drawn at
        u32 dark = 0;      ///< spots found dark
        u32 kept_dark = 0; ///< loaded spots kept dark by their saved verdicts
    };
    [[nodiscard]] Counts TakeCounts();
    /// Whether a spot of the loaded maps stands within `within` metres of `at`.
    [[nodiscard]] bool Near(const Point& at, float within) const;
    /// Changes whenever the loaded maps' spots do.
    [[nodiscard]] u32 Version() const noexcept {
        return version;
    }

private:
    struct Spot {
        Point at{};
        u32 kind = 0;      ///< index into `kinds`
        bool seen = false; ///< a fire was drawn here
        bool dark = false; ///< found dark: nothing is placed here
        s32 verdict = -1;  ///< index into `verdicts`; -1: not judged yet
    };
    /// What a spot turned out to be, the last time it was judged. Saved.
    struct Verdict {
        u32 kind = 0;
        Point at{};
        bool dark = false; ///< found dark; else a fire was drawn there
    };
    struct Map {
        std::string name;
        std::vector<Spot> spots;
    };
    /// A map as the worker read it.
    struct Read {
        std::string name;
        std::vector<std::pair<std::string, Point>> spots; ///< kind, place
        u32 models = 0, unread = 0;
        float milliseconds = 0.0f;
    };

    static Read ReadMap(const std::string& name);
    [[nodiscard]] u32 KindOf(const std::string& kind);
    /// The saved verdict on a spot of `kind` at `at`, or -1.
    [[nodiscard]] s32 VerdictOf(u32 kind, const Point& at) const;
    void Judge(Spot& spot, bool dark);
    /// The fire of a kind for a texture, or null.
    [[nodiscard]] Fire* FireOf(u32 kind, u64 texture);
    [[nodiscard]] bool Trusted(const Fire& fire) const;
    /// The spot a fire at `at`, `width` across, belongs to, or null.
    [[nodiscard]] Spot* SpotOf(const Point& at, float width);
    void Learn(RtSpriteLights::Source& source);
    void Load();
    void Save();

    std::vector<Map> maps;
    std::vector<std::string> pending; ///< maps to read
    std::vector<std::string> kinds;
    std::vector<u32> kind_spots; ///< spots of each kind in the loaded maps
    std::vector<Fire> fires;
    std::vector<Verdict> verdicts;
    std::vector<std::vector<u32>> kind_verdicts; ///< each kind's, as indices
    Rules rules;
    u32 version = 0;
    bool unsaved = false;
    u32 frame = 0, saved_frame = 0;
    Counts counts;

    std::mutex mutex;
    std::optional<Read> read; ///< the worker's result (guarded by `mutex`)
    std::string reading;      ///< the map the worker is on
    std::jthread worker; ///< last: joined before the members above go
};

} // namespace Vulkan
