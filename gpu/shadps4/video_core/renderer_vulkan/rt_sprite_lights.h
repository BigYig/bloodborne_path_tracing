// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: sprite lights (docs/RT_SHADOWS.md, "Sprite lights").
//
// The game's flames and glows are sprites that emit no light. For each sprite texture marked a
// light source (RtSpriteMarks::Light), this class groups the sprites drawn each frame into
// sources, one per fire, and tracks each source's position, size and flicker. RtBounce turns
// every source into a lamp. CPU only.
#pragma once

#include <array>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class RtSpriteLights {
public:
    using Point = std::array<float, 3>;
    struct Texture {
        u64 key = 0; ///< fingerprint from Rasterizer::SpriteTextureOf
        u32 width = 0, height = 0;
    };

    /// The camera the frame's sprites were drawn from.
    struct Camera {
        std::array<float, 12> to_view{};      ///< world to view, 3 x 4, row major
        float scale_x = 1.0f, scale_y = 1.0f; ///< projection scales (signed)
        float front = -1.0f;                  ///< sign of view z in front of the camera
        bool valid = false;
        struct Seen {
            bool front = false;
            float x = 0.0f, y = 0.0f; ///< screen position, -1 to 1, y up
            float distance = 0.0f;    ///< metres
            float depth = 0.0f;       ///< metres along the view direction
        };
        [[nodiscard]] Seen Look(const Point& world) const;
        /// Whether the whole box is in view: at least `nearest` metres in front of the
        /// camera and inside `edge` of the half screen.
        [[nodiscard]] bool Holds(const Point& low, const Point& high, float edge,
                                 float nearest) const;
    };

    /// A sprite belongs to a source when it is within Join metres of the source's centre
    /// horizontally (plus the source's half width, up to WidthMost) and within Rise metres
    /// of its box vertically. Fires are taller than wide, hence the two limits.
    static constexpr float Join = 0.75f, WidthMost = 1.5f, Rise = 1.0f;
    /// A source drawn in one place for this many seconds is steady: it stays lit while it
    /// is off screen.
    static constexpr float Lasting = 2.0f;
    /// A source is moving (carried or thrown) when its sprites stay more than Moved metres
    /// outside the box they filled during its first Settles seconds, for MovedFrames frames.
    static constexpr float Moved = 0.75f, Settles = 1.0f;
    static constexpr u32 MovedFrames = 5;
    /// A steady source that returns to view is redrawn from its first sprite. For this
    /// many seconds it keeps its position and average brightness.
    static constexpr float Regrows = 1.0f;
    /// A steady source is dropped after this many frames on screen (inside EdgeIn of the
    /// half screen and within its extinction range) without being drawn. Near is the usual range.
    static constexpr u32 UnseenOnScreen = 30;
    static constexpr float EdgeIn = 0.85f, Near = 25.0f;
    /// The game draws only the sprites in view. A fire is measured (size, centre, average
    /// brightness) only while its box is wholly in view: inside EdgeIn of the half screen
    /// and at least NearestWhole metres in front of the camera.
    static constexpr float NearestWhole = 0.5f;
    /// Nor is a measured fire that shows under Thin of its usual sprite area, for up to
    /// ThinLongest seconds: the game draws a fire anew after it was out of view.
    static constexpr float Thin = 0.7f, ThinLongest = 4.0f;
    /// Frames a source takes to fade out.
    static constexpr u32 FadeFrames = 12;
    /// Flicker limits, the averaging window in seconds and the smoothing time in seconds.
    static constexpr float FlickerLow = 0.25f, FlickerHigh = 2.0f, AverageOver = 1.5f;
    static constexpr float FlickerFollows = 0.075f;
    /// Sprite sizes outside this range (metres) are treated as unknown.
    static constexpr float SmallestSize = 0.005f, LargestSize = 16.0f;
    static constexpr std::size_t SourcesMost = 192;
    /// Sources placed ahead of their sprites (Place) leave this many free for the drawn ones,
    /// and go when the camera is PlacedFar metres away.
    static constexpr std::size_t PlacedRoom = 32;
    static constexpr float PlacedFar = 80.0f;
    /// Missing sources placed before their first draw use the shorter extinction range.
    static constexpr float PlacedNear = 15.0f;
    void SetArea(u32 area);

    struct Source {
        u32 id = 0; ///< unique within the session
        Texture texture;
        Point at{};          ///< centre, weighted by sprite area, smoothed
        /// Bounding box of its sprites. Grows at once; shrinks slowly, and only while the
        /// fire is wholly in view.
        Point low{}, high{};
        float spread = 0.0f; ///< half the box diagonal, smoothed (metres)
        /// Extent of the flames (metres), averaged over time. `size` is the square root of
        /// the area the flames cover: about 0.09 for a candle, 2.2 for a pyre.
        float width = 0.0f, height = 0.0f, size = 0.0f;
        u32 sprites = 0;       ///< sprite count when last drawn
        float area = 0.0f;     ///< summed sprite area when last drawn (m2)
        float area_avg = 0.0f; ///< its average
        /// Summed sprite area weighted by each sprite's brightness, and its average.
        float glow = 0.0f, glow_avg = 0.0f;
        float fade = 0.0f;    ///< 0 (unlit) to 1 (fully lit)
        float flicker = 1.0f; ///< glow over its average; 1 at the average
        bool drawn = false;   ///< drawn in the frame just ended
        bool whole = true;    ///< drawn whole when last drawn (in view, its usual sprites)
        bool moving = false;  ///< carried or thrown
        bool steady = false;  ///< kept lit while off screen
        bool fixed_candle = false; ///< held at its observed position while in the area
        float age = 0.0f;     ///< seconds since first seen
        u32 undrawn = 0;      ///< frames since last drawn
        bool told = false;    ///< RtBounce has logged it
        bool placed = false;  ///< started by Place, not by its sprites
        bool seen = false;    ///< drawn at least once
        /// Measured whole for Settles seconds: its centre and size can be relied on.
        bool measured = false;
        bool learned = false; ///< RtSpriteSpots has taken it in

    private:
        friend class RtSpriteLights;
        Point anchor_low{}, anchor_high{}; ///< box filled while settling
        Point candle_last{};               ///< centre observed at the previous draw
        u32 candle_steps = 0;              ///< consecutive isolated steps away from the anchor
        float drawn_for = 0.0f;            ///< seconds drawn
        float whole_for = 0.0f;            ///< seconds drawn whole
        float part_avg = 0.0f;             ///< average brightness per area while drawn in part
        float thin_for = 0.0f;             ///< seconds showing under Thin of its usual area
        u32 unseen_on_screen = 0;
        u32 away = 0;        ///< consecutive frames outside the anchor box
        float regrow = 0.0f; ///< seconds left of Regrows
        bool fresh = true;
        // Accumulated while the frame is gathered:
        std::array<double, 3> sum{};
        double weight = 0.0;
        u32 count = 0;
        float frame_area = 0.0f, frame_glow = 0.0f;
        Point frame_low{}, frame_high{};
    };

    /// Adds one draw's sprites: world positions, sizes in metres (0 if unknown) and
    /// brightness 0-1 (assumed 1 when `glows` is empty). Only marked textures form sources;
    /// the others are kept for Pick.
    void Observe(const Texture& texture, bool marked, std::span<const Point> positions,
                 std::span<const float> sizes, std::span<const float> glows = {});
    /// Ends the frame: updates every source from the sprites observed since the last call.
    void EndFrame(const Camera& camera, float seconds);
    /// Starts a steady, lit source where the game's files put a fire the game has not drawn
    /// yet, with the extent and brightness measured on another fire of its kind. False when a
    /// source of the texture stands there already or the list has no room.
    bool Place(const Texture& texture, const Point& at, float width, float height, float size,
               float area, float glow);
    /// Drops the placed sources never drawn: all, or those over `beyond` metres from `from`.
    void DropPlaced();
    void DropPlaced(const Point& from, float beyond);
    /// A steady source put out: its spot was in view and near, and the game drew nothing.
    struct PutOut {
        u64 key = 0;
        Point at{};
        bool seen = false; ///< it had been drawn before
    };
    /// The sources put out since the last call.
    [[nodiscard]] std::vector<PutOut> TakePutOut() noexcept {
        return std::exchange(put_out, {});
    }
    /// All sources. Valid until the next EndFrame or Forget.
    [[nodiscard]] std::span<Source> Sources() noexcept {
        return sources;
    }

    /// The fire under the cursor.
    struct Picked {
        Point at{};
        Point low{}, high{};
        float spread = 0.0f;
        float size = 0.0f;
        u32 sprites = 0;
        u32 source = 0; ///< source id, 0 if the sprites belong to none
        bool fixed_candle = false;
    };
    /// Finds the texture's sprite nearest screen position (u, v) (0-1, v down) and returns
    /// the fire it belongs to. Empty when none of its sprites is in front of the camera.
    [[nodiscard]] std::optional<Picked> Pick(u64 key, const Camera& camera, float u,
                                             float v) const;
    /// Drops every source (on entering a new area).
    void Forget();

    /// Event counts since the last call, for the log.
    struct Counts {
        u32 started = 0; ///< new sources
        u32 faded = 0;   ///< sources that faded out
        u32 put_out = 0; ///< steady sources dropped while on screen
        u32 no_room = 0; ///< sprites skipped because the source list was full
        /// Frames a measured fire, wholly in view, showed under Thin of its usual area.
        u32 thin = 0;
    };
    [[nodiscard]] Counts TakeCounts() noexcept {
        return std::exchange(counts, {});
    }

private:
    struct Sprite {
        Point at{};
        float size = 0.0f;
        float glow = 1.0f;
    };
    /// One texture's sprites: those of the frame being gathered and of the last frame drawn.
    struct Drawn {
        Texture texture;
        bool marked = false;
        u32 idle = 0; ///< frames without a sprite
        std::vector<Sprite> sprites, last;
    };
    /// Frames `last` is kept for Pick after the texture stops being drawn.
    static constexpr u32 PickFrames = 30;

    /// Whether `p` belongs to a fire with the given centre and box. `across` receives the
    /// horizontal distance from the centre.
    [[nodiscard]] static bool Joins(const Point& p, const Point& middle, const Point& low,
                                    const Point& high, float* across);
    [[nodiscard]] static float SizeOf(const Point& low, const Point& high, float area,
                                      u32 sprites);
    /// Assigns each sprite of a marked texture to the nearest source, or starts a new one.
    void Gather(const Drawn& drawn);
    [[nodiscard]] static bool JoinsSource(const Texture& texture, const Point& at, const Source& s,
                                          const Point& low, const Point& high, float& across);
    /// Makes room for a new source by evicting an undrawn one. False if none can go.
    bool MakeRoom();

    std::vector<Drawn> frame;
    std::vector<Source> sources;
    std::vector<PutOut> put_out;
    /// For the log: the fires put out and when (`clock`). One the game draws again later
    /// was hidden, not out.
    struct Gone {
        u64 key = 0;
        Point at{};
        double when = 0.0;
    };
    std::vector<Gone> gone;
    double clock = 0.0; ///< seconds of EndFrame so far
    Counts counts;
    u32 area = 0;
    u32 next_id = 1;
};

} // namespace Vulkan
