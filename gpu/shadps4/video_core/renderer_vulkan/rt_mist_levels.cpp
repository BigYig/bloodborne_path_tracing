// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the heights the game's mist hint sprites float at (see rt_mist_levels.h).

#include <algorithm>
#include <cmath>
#include <limits>

#include "video_core/renderer_vulkan/rt_mist_levels.h"

namespace Vulkan {

namespace {
constexpr float SameLevel = 2.0f;   ///< m: sprites closer in height than this are one level
constexpr float SeenFirst = 8.0f;   ///< sprite sightings before a level counts at all
constexpr float SeenFull = 96.0f;   ///< sightings for its full weight (a sprite, 1.6 s in view)
constexpr float SeenMost = 4096.0f; ///< the count's cap
constexpr float MeanOver = 256.0f;  ///< sightings a level's height is averaged over
// A tile's weight by the sprites the game keeps in it (Share). Tiles where the game shows its
// mist hold about 2 to 8 sprites in the frames they have any; the rest hold 1 to 1.5.
constexpr float RateNone = 0.05f;   ///< sprites per frame: a tile with this few feeds nothing
constexpr float RateFull = 2.0f;    ///< ... and with this many, the mist's full depth
constexpr u32 RateOver = 240;       ///< watched frames a rate is the mean of (4 s)
// The tiles the camera watches: where the game would draw a sprite if it had one. The game
// leaves out what is behind the camera; walls and distance do not hide sprites.
constexpr float WatchFrom = 4.0f;   ///< m from the camera
constexpr float WatchTo = 40.0f;
constexpr float WatchWithin = 0.866f; ///< the cosine to the camera's look (30 degrees, x z)
constexpr float WatchLevel = 0.7f;  ///< minimum look length in x z: none while looking up or down
constexpr float MostAway = 1.0e6f;  ///< m from the origin: farther is not a sprite's position
constexpr u32 RebuildEvery = 15;    ///< Build calls (frames) between maps for new sightings
constexpr int NoSource = std::numeric_limits<int>::max(); ///< Build: no tile with a level yet

float Smooth(float lo, float hi, float x) {
    const float t = std::clamp((x - lo) / (hi - lo), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
} // namespace

float RtMistLevels::Weight(float seen) {
    return Smooth(SeenFirst, SeenFull, seen);
}

float RtMistLevels::Share(float rate) {
    return std::clamp((rate - RateNone) / (RateFull - RateNone), 0.0f, 1.0f);
}

void RtMistLevels::Rate(Tile& tile, float sprites) {
    tile.watched = std::min(tile.watched + 1, RateOver);
    tile.rate += (sprites - tile.rate) / float(tile.watched);
}

void RtMistLevels::Watch(u32 area, float eye_x, float eye_z, float look_x, float look_z) {
    ++frame;
    for (Tile* tile : drawn) {
        Rate(*tile, float(tile->now));
        tile->now = 0;
        tile->drawn_at = frame;
    }
    drawn.clear();
    const auto found = areas.find(area);
    const float level = std::hypot(look_x, look_z);
    if (found == areas.end() || !(level > WatchLevel)) {
        return;
    }
    look_x /= level;
    look_z /= level;
    const int ex = int(std::floor(eye_x / TileSize)), ez = int(std::floor(eye_z / TileSize));
    const int reach = int(std::ceil(WatchTo / TileSize));
    for (int z = ez - reach; z <= ez + reach; ++z) {
        for (int x = ex - reach; x <= ex + reach; ++x) {
            const float dx = (float(x) + 0.5f) * TileSize - eye_x;
            const float dz = (float(z) + 0.5f) * TileSize - eye_z;
            const float away = std::hypot(dx, dz);
            if (away < WatchFrom || away > WatchTo ||
                dx * look_x + dz * look_z < WatchWithin * away) {
                continue;
            }
            const auto tile = found->second.find(Key(x, z));
            if (tile != found->second.end() && tile->second.drawn_at != frame &&
                tile->second.rate > 0.0f) {
                Rate(tile->second, 0.0f);
                dirty = true;
            }
        }
    }
}

void RtMistLevels::ObserveLevel(Tile& tile, float height) {
    for (int l = 0; l < 2; ++l) {
        if (tile.seen[l] > 0.0f && std::abs(tile.height[l] - height) < SameLevel) {
            // A running mean over the last MeanOver sightings: a level settles, and still
            // follows sprites that moved.
            tile.seen[l] = std::min(tile.seen[l] + 1.0f, SeenMost);
            tile.height[l] += (height - tile.height[l]) / std::min(tile.seen[l], MeanOver);
            return;
        }
    }
    for (int l = 0; l < 2; ++l) {
        if (tile.seen[l] <= 0.0f) {
            tile.height[l] = height;
            tile.seen[l] = 1.0f;
            return;
        }
    }
    // A third level: it wears the weaker of the two down and takes its place once that is gone.
    const int weakest = tile.seen[1] < tile.seen[0] ? 1 : 0;
    tile.seen[weakest] -= 1.0f;
    if (tile.seen[weakest] <= 0.0f) {
        tile.height[weakest] = height;
        tile.seen[weakest] = 1.0f;
    }
}

void RtMistLevels::Observe(u32 area, std::span<const Point> sprites) {
    if (area == 0 || sprites.empty()) {
        return;
    }
    Tiles& tiles = areas[area];
    for (const Point& at : sprites) {
        // A position that is not a number, or too far out for a tile's coordinates, is skipped.
        if (!(std::abs(at[0]) < MostAway && std::abs(at[1]) < MostAway &&
              std::abs(at[2]) < MostAway)) {
            continue;
        }
        const int tx = int(std::floor(at[0] / TileSize)), tz = int(std::floor(at[2] / TileSize));
        Tile& tile = tiles[Key(tx, tz)];
        ObserveLevel(tile, at[1]);
        if (tile.now++ == 0) {
            drawn.push_back(&tile);
        }
        dirty = true;
    }
}

bool RtMistLevels::Build(u32 area, float eye_x, float eye_z, float reach, float follow,
                         std::array<int, 2>& first, std::span<MapTile> map) {
    reach = std::clamp(reach, 0.0f, MaxReach);
    follow = std::clamp(follow, 0.0f, 1.0f);
    const std::array<int, 2> now{int(std::floor(eye_x / TileSize)) - int(Side / 2),
                                 int(std::floor(eye_z / TileSize)) - int(Side / 2)};
    // New sightings alone (a level's running mean moving a little) wait RebuildEvery calls.
    const bool same = area == built_area && now == built_first && reach == built_reach &&
                      follow == built_follow;
    ++calls;
    if (same && (!dirty || calls < RebuildEvery)) {
        return false;
    }
    calls = 0;
    dirty = false;
    built_area = area;
    built_first = now;
    built_reach = reach;
    built_follow = follow;
    first = now;
    last = {};
    std::fill(map.begin(), map.end(), MapTile{});
    const auto found = areas.find(area);
    if (found == areas.end() || map.size() < size_t(Side) * Side) {
        return true;
    }
    const Tiles& tiles = found->second;
    // The nearest tile with a level, for every tile of the map and a margin of the reach round
    // it: an 8-neighbour sweep there and back carrying the offset to the source (8SSEDT).
    const int margin = int(std::ceil(reach / TileSize));
    const int side = int(Side) + 2 * margin;
    nearest.assign(size_t(side) * side * 2, NoSource);
    const auto at = [&](int x, int z) { return &nearest[(size_t(z) * side + x) * 2]; };
    for (const auto& [key, tile] : tiles) {
        if (std::max(Weight(tile, 0, follow), Weight(tile, 1, follow)) <= 0.0f) {
            continue;
        }
        const int x = int(u32(key >> 32)) - now[0] + margin;
        const int z = int(u32(key)) - now[1] + margin;
        if (x >= 0 && z >= 0 && x < side && z < side) {
            int* o = at(x, z);
            o[0] = o[1] = 0;
        }
    }
    const auto take = [&](int x, int z, int dx, int dz) {
        const int sx = x + dx, sz = z + dz;
        if (sx < 0 || sz < 0 || sx >= side || sz >= side) {
            return;
        }
        const int* from = at(sx, sz);
        if (from[0] == NoSource) {
            return;
        }
        int* to = at(x, z);
        const int ox = from[0] + dx, oz = from[1] + dz;
        if (to[0] == NoSource || ox * ox + oz * oz < to[0] * to[0] + to[1] * to[1]) {
            to[0] = ox;
            to[1] = oz;
        }
    };
    for (int z = 0; z < side; ++z) {
        for (int x = 0; x < side; ++x) {
            take(x, z, -1, 0);
            take(x, z, 0, -1);
            take(x, z, -1, -1);
            take(x, z, 1, -1);
        }
        for (int x = side - 1; x >= 0; --x) {
            take(x, z, 1, 0);
        }
    }
    for (int z = side - 1; z >= 0; --z) {
        for (int x = side - 1; x >= 0; --x) {
            take(x, z, 1, 0);
            take(x, z, 0, 1);
            take(x, z, 1, 1);
            take(x, z, -1, 1);
        }
        for (int x = 0; x < side; ++x) {
            take(x, z, -1, 0);
        }
    }
    last.lowest = std::numeric_limits<float>::max();
    last.highest = std::numeric_limits<float>::lowest();
    for (int z = 0; z < int(Side); ++z) {
        for (int x = 0; x < int(Side); ++x) {
            const int* o = at(x + margin, z + margin);
            if (o[0] == NoSource) {
                continue;
            }
            const float apart = TileSize * std::sqrt(float(o[0] * o[0] + o[1] * o[1]));
            if (apart > reach && apart > 0.0f) {
                continue;
            }
            const auto source = tiles.find(Key(now[0] + x + o[0], now[1] + z + o[1]));
            if (source == tiles.end()) {
                continue;
            }
            const float fade = apart > 0.0f ? 1.0f - Smooth(0.5f * reach, reach, apart) : 1.0f;
            const Tile& tile = source->second;
            MapTile& out = map[size_t(z) * Side + x];
            bool any = false;
            for (int l = 0; l < 2; ++l) {
                const float weight = Weight(tile, l, follow) * fade;
                if (weight <= 0.0f) {
                    continue;
                }
                out[2 * l] = tile.height[l];
                out[2 * l + 1] = weight;
                last.lowest = std::min(last.lowest, tile.height[l]);
                last.highest = std::max(last.highest, tile.height[l]);
                any = true;
            }
            last.mapped += any ? 1 : 0;
        }
    }
    if (last.mapped == 0) {
        last.lowest = last.highest = 0.0f;
    }
    return true;
}

RtMistLevels::Counts RtMistLevels::Stats(u32 area) const {
    Counts counts = last;
    const auto found = areas.find(area);
    if (found != areas.end()) {
        for (const auto& [key, tile] : found->second) {
            const u32 levels = (Weight(tile.seen[0]) > 0.0f ? 1 : 0) +
                               (Weight(tile.seen[1]) > 0.0f ? 1 : 0);
            counts.tiles += levels > 0 ? 1 : 0;
            counts.levels += levels;
        }
    }
    return counts;
}

RtMistLevels::AroundTiles RtMistLevels::Around(u32 area, float eye_x, float eye_z) const {
    AroundTiles out;
    out.fill(-1.0f);
    const auto found = areas.find(area);
    if (found == areas.end()) {
        return out;
    }
    const int ex = int(std::floor(eye_x / TileSize)), ez = int(std::floor(eye_z / TileSize));
    for (int z = 0; z < AroundSide; ++z) {
        for (int x = 0; x < AroundSide; ++x) {
            const auto tile =
                found->second.find(Key(ex + x - AroundSide / 2, ez + z - AroundSide / 2));
            if (tile != found->second.end() && Learned(tile->second)) {
                out[size_t(z) * AroundSide + x] = tile->second.rate;
            }
        }
    }
    return out;
}

std::array<u32, 6> RtMistLevels::SpritesAFrame(u32 area) const {
    std::array<u32, 6> out{};
    const auto found = areas.find(area);
    if (found == areas.end()) {
        return out;
    }
    for (const auto& [key, tile] : found->second) {
        if (!Learned(tile)) {
            continue;
        }
        size_t bin = 0;
        for (const float most : {0.1f, 0.25f, 0.5f, 1.0f, 2.0f}) {
            bin += tile.rate >= most ? 1 : 0;
        }
        ++out[bin];
    }
    return out;
}

} // namespace Vulkan
