// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: bursts of the game's sprites (docs/RT_SHADOWS.md, "Dust bursts punch the fog"). Dust
// thrown up by a heavy attack, sparks and blood are sprites that appear at a place and are gone
// within seconds.
//
// The game's events are not visible, but it draws its particles as point lists that carry each
// sprite's world matrix (Rasterizer's NoteSpritePositions). Each frame, a texture's sprites near
// the camera are gathered into bursts: a sprite within Join of a burst's previous-frame sprites
// joins it, otherwise it starts a new one. A burst ends after Gone frames with none drawn.
//
// - A burst of a texture marked Bursts (RtSpriteMarks::Bursts) punches the fog with a ball as
//   wide as the burst: when it starts, and each time it has grown by Grown during its first
//   GrowsFor seconds (EndFrame's punches; RtBounce sends them to the flow). A later wave of
//   sprites (a new hit near a burst still drawn) punches again, as a new start.
// - Every ended burst is listed per texture (Lately), marked or not, so the menu can mark a
//   slam's dust after it happened.
// Sprites drawn at one place for longer than Longest are a steady source (a chimney, a torch),
// not a burst. Its place is kept until Forget, and sprites that start there again punch nothing.
// A burst that came in waves is a fight's dust and never becomes a steady source. CPU only.
#pragma once

#include <array>
#include <chrono>
#include <span>
#include <utility>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class RtSpriteBursts {
public:
    using Point = std::array<float, 3>;
    struct Texture {
        u64 key = 0; ///< Rasterizer::SpriteTextureOf's fingerprint
        u32 width = 0, height = 0;
    };

    /// Sprites farther than this from the camera are not followed (m; the flow's grid ends
    /// 16 m out).
    static constexpr float Reach = 24.0f;
    /// A sprite this near a burst's sprites of the frame before is the burst's (m).
    static constexpr float Join = 1.5f;
    /// A burst ends after this many frames with none of its sprites drawn.
    static constexpr u32 Gone = 15;
    /// Sprites drawn at one place longer than this (s) are a steady source, not a burst.
    static constexpr float Longest = 5.0f;
    /// A burst punches the fog over its first GrowsFor seconds: when first seen, then each
    /// time it is Grown times as wide as at its last punch.
    static constexpr float GrowsFor = 1.0f, Grown = 1.5f;
    /// A wave: past its growth (GrowsFor s since its start or last wave), a burst's sprite
    /// count is at least WaveMore above its recent count and WaveShare times it. The recent
    /// count eases up with time constant WaveEase (s) and follows a drop at once.
    static constexpr u32 WaveMore = 2;
    static constexpr float WaveShare = 1.5f, WaveEase = 0.3f;
    /// A punch's ball radius (m): the burst's radius, clamped to these.
    static constexpr float Narrowest = 1.0f, Widest = 8.0f;
    /// A sprite's size (its matrix's longest column, m) counts when it is within these.
    static constexpr float SmallestSize = 0.01f, LargestSize = 32.0f;

    /// One sprite draw's sprites this frame: world positions and sizes (m; 0 if unknown).
    /// `marked`: the texture's bursts punch the fog.
    void Observe(const Texture& texture, bool marked, std::span<const Point> positions,
                 std::span<const float> sizes);

    /// A burst of a marked texture punches the fog.
    struct Punch {
        Point at{};          ///< the burst's middle (world)
        float radius = 0.0f; ///< the ball's (m), Narrowest to Widest
        u32 burst = 0;       ///< the burst's id (unique this session)
        bool first = false;  ///< first punch of the burst or of a wave; otherwise it has grown
        bool wave = false;   ///< a wave's first punch
        Texture texture;
        u32 sprites = 0;     ///< the burst's sprites this frame
        float spread = 0.0f; ///< its sprites' middles reach this far from its middle (m)
        float size = 0.0f;   ///< its largest sprite (m; 0: not known)
        float age = 0.0f;    ///< s since the burst was first seen
    };
    /// Closes a frame of Observe calls; called every frame. `eye` is the camera (world),
    /// `seconds` the frame's length. Returns the frame's punches (valid until the next call).
    std::span<const Punch> EndFrame(const Point& eye, float seconds);

    /// A texture's latest burst that came and went (shorter than Longest).
    struct Seen {
        Texture texture;
        u32 bursts = 0;        ///< this texture's bursts so far, this one included
        u32 sprites = 0;       ///< the most it had in a frame
        float radius = 0.0f;   ///< its largest (m): its spread + half its largest sprite
        float lasted = 0.0f;   ///< s
        float distance = 0.0f; ///< from the camera when first seen (m)
        std::chrono::steady_clock::time_point ended{};
    };
    /// The textures whose bursts came and went in the last LatelyKept seconds, the widest
    /// first, LatelyMost at most.
    static constexpr float LatelyKept = 120.0f;
    static constexpr std::size_t LatelyMost = 12;
    [[nodiscard]] std::span<const Seen> Lately() const noexcept {
        return lately;
    }

    /// On a new area, drops the bursts in flight and the steady sources' places. Lately stays,
    /// since the textures are the same everywhere.
    void Forget();

    /// For the log, since the last call: bursts that ended (all, and those of marked
    /// textures), punches, marked bursts that started at a steady source's place (no punch),
    /// bursts that punched and then stayed (a steady source seen for the first time), waves.
    struct Counts {
        u32 ended = 0, ended_marked = 0, punches = 0, at_steady = 0, stayed = 0, waves = 0;
    };
    [[nodiscard]] Counts TakeCounts() noexcept {
        return std::exchange(counts, {});
    }

private:
    struct Box {
        Point low{}, high{};
        void Take(const Point& p);
        [[nodiscard]] float Apart(const Point& p) const; ///< m from the box (0 inside)
        [[nodiscard]] Point Middle() const;
        [[nodiscard]] float Spread() const; ///< half its longest side
    };
    struct Burst {
        u32 id = 0;
        Texture texture;
        bool marked = false;
        Box box;             ///< its sprites of the frame it was last drawn in
        Box next;            ///< ... of the frame being gathered
        Point first{};       ///< where it was first seen
        u32 sprites = 0;     ///< in `next` so far
        float size = 0.0f;   ///< the largest sprite in `next` so far
        u32 most = 0;        ///< the most sprites it had in a frame
        float widest = 0.0f; ///< its largest radius (m)
        float largest = 0.0f;      ///< its largest sprite (m)
        float first_radius = 0.0f; ///< its radius when first seen (m)
        float age = 0.0f;    ///< s since first seen
        float lived = 0.0f;  ///< its age when it was last drawn
        u32 undrawn = 0;     ///< frames since it was last drawn
        float distance = 0.0f;   ///< from the camera when first seen (m)
        float punched = 0.0f;    ///< the radius of its last punch (0: none yet)
        float lately = 0.0f;     ///< recent sprites per frame (eased; WaveEase)
        float wave_age = 0.0f;   ///< its age at its last wave (0: its start)
        u32 waves = 0;           ///< waves so far
        bool steady = false;     ///< it started at a steady source's place, or outlived Longest
        bool fresh = false;      ///< first seen in the frame being gathered
    };
    struct Sprite {
        Point at{};
        float size = 0.0f;
    };
    /// A frame's sprites of one texture (the lists are kept from frame to frame).
    struct Drawn {
        Texture texture;
        bool marked = false;
        std::vector<Sprite> sprites;
    };
    struct Steady {
        u64 key = 0;
        Point at{};
        float radius = 0.0f;
    };
    static constexpr std::size_t SteadyMost = 256;
    /// The log's `RT sprites: burst` lines: every burst of a marked texture; of any other the
    /// first LinesEach, then only one wider than all before it, so a long fight stays
    /// readable. At most LinesMost a session.
    static constexpr u32 LinesMost = 1000, LinesEach = 8;

    /// Gathers a frame's sprites of one texture into bursts: each joins the nearest or starts
    /// a new one.
    void Gather(const Drawn& drawn, const Point& eye);
    /// A burst has ended: counted, listed (Lately) and logged, unless a steady source's.
    void Ended(const Burst& burst);
    /// A burst's radius (m): how far its sprites' middles spread, and half its largest sprite.
    [[nodiscard]] static float Radius(const Box& box, float size);

    std::vector<Drawn> frame;  ///< this frame's sprites by texture
    std::vector<Burst> bursts; ///< in flight
    std::vector<Steady> steady;
    std::vector<Seen> lately;
    std::vector<Punch> punches;
    /// Each texture's bursts so far this session (Seen::bursts) and the widest of them.
    struct Total {
        u64 key = 0;
        u32 bursts = 0;
        float widest = 0.0f;
    };
    std::vector<Total> totals;
    Counts counts;
    u32 next_id = 1;
    u32 lines = 0; ///< `RT sprites: burst` lines printed (capped)
};

} // namespace Vulkan
