// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the heights at which the game's sprites marked mist hint float, learned per area, and
// the map the fog reads to spread mist at those heights around them (docs/RT_SHADOWS.md, "Mist
// at the sprites' level").
//
// The game draws such sprites as point lists that carry each sprite's world position
// (Rasterizer's NoteSpritePositions). Every frame a hint sprite is drawn, its height is kept
// for its 4 m tile of ground (at most two levels per tile, for a bridge over a street). Heights
// stay for as long as the game runs, whether or not the camera still sees the sprite, until a
// hint mark is removed (Forget). Around the camera the tiles become a map: a tile with no
// sprite of its own takes the levels of the nearest one that has, fading out by the reach.
// CPU only.
//
// A tile's weight follows how many sprites the game keeps in it (Watch). Most learned tiles
// see a lone sprite now and then; the few where the game shows its mist hold several every
// frame, and get a deeper mist.
#pragma once

#include <algorithm>
#include <array>
#include <span>
#include <unordered_map>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class RtMistLevels {
public:
    static constexpr float TileSize = 4.0f;  ///< m (rt_bounce.comp reads it from FogParams)
    static constexpr u32 Side = 48;          ///< map tiles per side: 192 m around the camera
    static constexpr float MaxReach = 64.0f; ///< m
    /// A map tile: two levels, each the sprites' height (world, m) and its weight (0-1).
    using MapTile = std::array<float, 4>;

    using Point = std::array<float, 3>;

    /// One draw's hint sprites this frame (world positions) in `area` (0: not known, ignored).
    void Observe(u32 area, std::span<const Point> sprites);

    /// Closes a frame of Observe calls; call it every frame. A tile's rate (sprites per frame)
    /// is a mean over the frames it was watched: those in which the game drew a sprite in it,
    /// and those in which it drew none while the camera at `eye`, looking along `look` (x, z),
    /// faced it. A tile the camera has not looked at yet keeps the rate of the frames it had
    /// sprites in, so mist stands ready where the player has not been and thins to the game's
    /// own where they look.
    void Watch(u32 area, float eye_x, float eye_z, float look_x, float look_z);

    /// Drops every level learned. Used when a texture's hint mark is removed, since its
    /// sprites' levels are mixed in with the rest.
    void Forget() {
        areas.clear();
        drawn.clear();
        dirty = true;
        built_area = ~0u;
    }

    /// The map around the camera (world x, z; m) for `area`, with the tiles' levels spread
    /// `reach` m. Returns false when nothing changed since the last call; the map and `first`
    /// are then left as they are. `first` is the map's first tile (world tile x, z).
    /// `follow` (0-1): how far a tile's weight follows its sprites per frame (0: every
    /// learned tile weighs the same).
    bool Build(u32 area, float eye_x, float eye_z, float reach, float follow,
               std::array<int, 2>& first, std::span<MapTile> map);

    struct Counts {
        u32 tiles = 0;   ///< learned in the area
        u32 levels = 0;  ///< over those tiles
        u32 mapped = 0;  ///< the last map's tiles with fog
        float lowest = 0.0f, highest = 0.0f; ///< the last map's levels (m)
    };
    [[nodiscard]] Counts Stats(u32 area) const;

    /// For the log: the tiles around the camera, AroundSide per side, each with the sprites the
    /// game keeps in it per frame (Watch's rate; below 0: no tile learned).
    static constexpr int AroundSide = 9;
    using AroundTiles = std::array<float, AroundSide * AroundSide>;
    [[nodiscard]] AroundTiles Around(u32 area, float eye_x, float eye_z) const;
    /// Of the area's learned tiles, how many keep under 0.1, 0.25, 0.5, 1, 2 and more sprites
    /// per frame.
    [[nodiscard]] std::array<u32, 6> SpritesAFrame(u32 area) const;

private:
    struct Tile {
        std::array<float, 2> height{}; ///< the sprites' height, m
        std::array<float, 2> seen{};   ///< sprite sightings (0: no level)
        u32 now = 0;                   ///< sprites drawn in it this frame so far
        u32 watched = 0;               ///< frames its rate is the mean of (Watch)
        u32 drawn_at = 0;              ///< the frame any was last drawn in it
        float rate = 0.0f;             ///< sprites per frame
    };
    using Tiles = std::unordered_map<u64, Tile>;

    static u64 Key(int x, int z) {
        return (u64(u32(x)) << 32) | u32(z);
    }
    static void ObserveLevel(Tile& tile, float height);
    static float Weight(float seen);
    /// A tile with a level that counts, whatever its rate.
    static bool Learned(const Tile& tile) {
        return std::max(Weight(tile.seen[0]), Weight(tile.seen[1])) > 0.0f;
    }
    static float Share(float rate);
    static float Weight(const Tile& tile, int level, float follow) {
        return Weight(tile.seen[level]) * (1.0f - follow * (1.0f - Share(tile.rate)));
    }
    static void Rate(Tile& tile, float sprites);

    std::unordered_map<u32, Tiles> areas;
    std::vector<Tile*> drawn; ///< the tiles with sprites this frame (Watch closes the frame)
    u32 frame = 0;            ///< Watch calls
    // What the last map was built from.
    bool dirty = true;
    u32 calls = 0; ///< Build calls since the last map
    u32 built_area = ~0u;
    std::array<int, 2> built_first{};
    float built_reach = -1.0f, built_follow = -1.0f;
    Counts last;
    std::vector<int> nearest; ///< Build's scratch: per tile, the offset to the nearest source
};

} // namespace Vulkan
