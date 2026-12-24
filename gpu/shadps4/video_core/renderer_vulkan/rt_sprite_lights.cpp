// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_sprite_lights.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace Vulkan {

namespace {

using Point = RtSpriteLights::Point;

constexpr u64 CandleFlame = 0xa8538732a2a020b5ULL;

bool CandleTexture(const RtSpriteLights::Texture& texture) {
    return texture.key == CandleFlame && texture.width == 128 && texture.height == 64;
}

bool JoinsCandle(const Point& at, const Point& anchor, float& across) {
    across = std::hypot(at[0] - anchor[0], at[2] - anchor[2]);
    const float height = std::abs(at[1] - anchor[1]);
    // Nearby flames can share a stand. Wider joins require the height change of a tier.
    return (across < RtSpriteLights::Join && height <= 0.25f) ||
           (across <= 1.65f && std::abs(height - 0.32f * across) <= 0.13f);
}

float Distance(const Point& a, const Point& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

void Grow(Point& low, Point& high, const Point& p) {
    for (size_t axis = 0; axis < 3; ++axis) {
        low[axis] = std::min(low[axis], p[axis]);
        high[axis] = std::max(high[axis], p[axis]);
    }
}

/// Distance between two boxes, 0 if they touch or overlap.
float Gap(const Point& a_low, const Point& a_high, const Point& b_low, const Point& b_high) {
    Point off{};
    for (size_t axis = 0; axis < 3; ++axis) {
        off[axis] = std::max({a_low[axis] - b_high[axis], b_low[axis] - a_high[axis], 0.0f});
    }
    return std::hypot(off[0], off[1], off[2]);
}

} // namespace

RtSpriteLights::Camera::Seen RtSpriteLights::Camera::Look(const Point& w) const {
    const auto row = [&](size_t r) {
        return to_view[r * 4] * w[0] + to_view[r * 4 + 1] * w[1] + to_view[r * 4 + 2] * w[2] +
               to_view[r * 4 + 3];
    };
    const float vx = row(0), vy = row(1), vz = row(2);
    Seen seen;
    seen.distance = std::hypot(vx, vy, vz);
    seen.depth = vz * front;
    seen.front = seen.depth > 0.0f;
    if (seen.front) {
        seen.x = vx * scale_x / vz;
        seen.y = vy * scale_y / vz;
    }
    return seen;
}

bool RtSpriteLights::Camera::Holds(const Point& low, const Point& high, float edge,
                                   float nearest) const {
    for (u32 corner = 0; corner < 8; ++corner) {
        const Seen seen = Look({corner & 1 ? high[0] : low[0], corner & 2 ? high[1] : low[1],
                                corner & 4 ? high[2] : low[2]});
        if (seen.depth < nearest || std::abs(seen.x) > edge || std::abs(seen.y) > edge) {
            return false;
        }
    }
    return true;
}

bool RtSpriteLights::Joins(const Point& p, const Point& middle, const Point& low,
                           const Point& high, float* across) {
    // y is up.
    const float off = std::hypot(p[0] - middle[0], p[2] - middle[2]);
    if (across) {
        *across = off;
    }
    const float half_width = 0.5f * std::max(high[0] - low[0], high[2] - low[2]);
    return off < Join + std::min(half_width, WidthMost) && p[1] > low[1] - Rise &&
           p[1] < high[1] + Rise;
}

float RtSpriteLights::SizeOf(const Point& low, const Point& high, float area, u32 sprites) {
    if (sprites == 0) {
        return 0.0f;
    }
    const float sprite = std::sqrt(area / float(sprites));
    const float across = std::max(high[0] - low[0], high[2] - low[2]) + sprite;
    const float tall = high[1] - low[1] + sprite;
    return std::sqrt(std::min(area, across * tall));
}

void RtSpriteLights::Observe(const Texture& texture, bool marked,
                             std::span<const Point> positions, std::span<const float> sizes,
                             std::span<const float> glows) {
    if (texture.key == 0 || positions.empty()) {
        return;
    }
    auto drawn = std::ranges::find(frame, texture.key,
                                   [](const Drawn& d) { return d.texture.key; });
    if (drawn == frame.end()) {
        frame.emplace_back().texture = texture;
        drawn = frame.end() - 1;
    }
    drawn->marked = marked;
    for (size_t i = 0; i < positions.size(); ++i) {
        const Point& at = positions[i];
        if (!std::isfinite(at[0]) || !std::isfinite(at[1]) || !std::isfinite(at[2])) {
            continue;
        }
        float size = i < sizes.size() ? sizes[i] : 0.0f;
        if (!std::isfinite(size) || size < SmallestSize || size > LargestSize) {
            size = 0.0f; // unknown
        }
        const float glow = i < glows.size() && std::isfinite(glows[i])
                               ? std::clamp(glows[i], 0.0f, 1.0f)
                               : 1.0f;
        drawn->sprites.push_back({at, size, glow});
    }
}

void RtSpriteLights::SetArea(u32 new_area) {
    if (area == new_area) {
        return;
    }
    // Buffered observations belong to the previous area along with its candle sources.
    std::erase_if(sources, [](const Source& source) { return CandleTexture(source.texture); });
    std::erase_if(frame, [](const Drawn& drawn) { return CandleTexture(drawn.texture); });
    std::erase_if(gone, [](const Gone& light) { return light.key == CandleFlame; });
    std::erase_if(put_out, [](const PutOut& light) { return light.key == CandleFlame; });
    area = new_area;
}

bool RtSpriteLights::MakeRoom() {
    if (sources.size() < SourcesMost) {
        return true;
    }
    // Evict an undrawn source: a non-steady one first, then one placed and never drawn, then
    // the one undrawn longest.
    const auto rank = [](const Source& s) {
        if (s.fixed_candle) {
            return -1;
        }
        return !s.steady ? 2 : s.placed && !s.seen ? 1 : 0;
    };
    Source* out = nullptr;
    for (Source& s : sources) {
        if (s.count > 0 || s.fresh || s.undrawn == 0) {
            continue;
        }
        if (!out || rank(s) > rank(*out) || (rank(s) == rank(*out) && s.undrawn > out->undrawn)) {
            out = &s;
        }
    }
    if (!out) {
        ++counts.no_room;
        return false;
    }
    sources.erase(sources.begin() + (out - sources.data()));
    return true;
}

bool RtSpriteLights::Place(const Texture& texture, const Point& at, float width, float height,
                           float size, float area, float glow) {
    if (texture.key == 0 || sources.size() + PlacedRoom > SourcesMost) {
        return false;
    }
    for (const Source& s : sources) {
        float across = 0.0f;
        if (s.texture.key == texture.key && JoinsSource(texture, at, s, s.low, s.high, across)) {
            return false;
        }
    }
    Source& s = sources.emplace_back();
    s.id = next_id++;
    s.texture = texture;
    s.at = at;
    const Point half{0.5f * width, 0.5f * height, 0.5f * width};
    for (size_t axis = 0; axis < 3; ++axis) {
        s.low[axis] = at[axis] - half[axis];
        s.high[axis] = at[axis] + half[axis];
    }
    s.anchor_low = s.low;
    s.anchor_high = s.high;
    s.spread = 0.5f * Distance(s.low, s.high);
    s.width = width;
    s.height = height;
    s.size = size;
    s.area = s.area_avg = area;
    s.glow = s.glow_avg = glow;
    s.fade = 1.0f;
    s.steady = true;
    s.placed = true;
    s.told = true;
    // As a fire measured before and long out of view: when its sprites come, it keeps its
    // place and averages while they are drawn anew.
    s.fresh = false;
    s.drawn_for = Lasting;
    s.whole_for = Settles;
    s.undrawn = UnseenOnScreen;
    return true;
}

void RtSpriteLights::DropPlaced() {
    std::erase_if(sources, [](const Source& s) { return s.placed && !s.seen; });
}

void RtSpriteLights::DropPlaced(const Point& from, float beyond) {
    std::erase_if(sources, [&](const Source& s) {
        return s.placed && !s.seen && Distance(s.at, from) > beyond;
    });
}

bool RtSpriteLights::JoinsSource(const Texture& texture, const Point& at, const Source& s,
                                const Point& low, const Point& high, float& across) {
    if (CandleTexture(texture) && CandleTexture(s.texture) && !s.moving) {
        return JoinsCandle(at, s.at, across);
    }
    return Joins(at, s.at, low, high, &across);
}

void RtSpriteLights::Gather(const Drawn& drawn) {
    const bool candle = CandleTexture(drawn.texture);
    for (const Sprite& sprite : drawn.sprites) {
        Source* nearest = nullptr;
        Source* shifted = nullptr;
        float nearest_across = 0.0f;
        float shift_distance = 0.0f;
        for (Source& s : sources) {
            if (s.texture.key != drawn.texture.key) {
                continue;
            }
            // Ordinary fires use the box. A candle joins relative to its fixed centre.
            Point low = s.low, high = s.high;
            if (s.count > 0) {
                Grow(low, high, s.frame_low);
                Grow(low, high, s.frame_high);
            }
            float across = 0.0f;
            if (JoinsSource(drawn.texture, sprite.at, s, low, high, across)) {
                if (!nearest || across < nearest_across) {
                    nearest = &s;
                    nearest_across = across;
                }
            } else if (candle && s.fixed_candle && s.count == 0 && across <= 0.15f) {
                // A lone flame lifted off its anchor at the same horizontal spot is moving.
                const float distance = Distance(sprite.at, s.at);
                if (distance <= Moved && (!shifted || distance < shift_distance)) {
                    shifted = &s;
                    shift_distance = distance;
                }
            }
        }
        if (!nearest && shifted) {
            shifted->fixed_candle = false;
            shifted->moving = true;
            shifted->steady = false;
            shifted->measured = false;
            nearest = shifted;
        }
        if (!nearest) {
            if (!MakeRoom()) {
                continue;
            }
            Source& s = sources.emplace_back();
            s.id = next_id++;
            s.texture = drawn.texture;
            s.at = s.low = s.high = s.anchor_low = s.anchor_high = sprite.at;
            ++counts.started;
            const auto back = std::ranges::find_if(gone, [&](const Gone& g) {
                return g.key == s.texture.key &&
                       std::hypot(g.at[0] - s.at[0], g.at[1] - s.at[1], g.at[2] - s.at[2]) < Join;
            });
            if (back != gone.end()) {
                std::printf("RT sprite lights: the fire put out at (%.2f %.2f %.2f) is drawn "
                            "again %.1f s later: the game had not drawn it, it was not out\n",
                            back->at[0], back->at[1], back->at[2], clock - back->when);
                gone.erase(back);
            }
            nearest = &s;
        }
        Source& s = *nearest;
        // A sprite of unknown size counts as 10 cm.
        const float area = sprite.size > 0.0f ? sprite.size * sprite.size : 0.01f;
        if (s.count == 0) {
            if (candle && CandleTexture(s.texture) && !s.moving && !s.seen) {
                // Pin to an observed position so partial draws cannot shift the anchor.
                s.at = sprite.at;
                s.fixed_candle = true;
            }
            s.frame_low = s.frame_high = sprite.at;
        }
        Grow(s.frame_low, s.frame_high, sprite.at);
        for (size_t axis = 0; axis < 3; ++axis) {
            s.sum[axis] += double(area) * sprite.at[axis];
        }
        s.weight += area;
        s.frame_area += area;
        s.frame_glow += area * sprite.glow;
        ++s.count;
    }
}

void RtSpriteLights::EndFrame(const Camera& camera, float seconds) {
    clock += seconds;
    for (Drawn& drawn : frame) {
        if (drawn.sprites.empty()) {
            if (++drawn.idle > PickFrames) {
                drawn.last.clear();
            }
            continue;
        }
        drawn.idle = 0;
        if (drawn.marked) {
            Gather(drawn);
        }
        drawn.last.swap(drawn.sprites);
        drawn.sprites.clear();
    }
    // Forget textures not drawn for a long time.
    std::erase_if(frame, [](const Drawn& d) { return d.idle > 3600; });

    // Merge sources of one texture that have grown into the same fire. A tall fire can start
    // as two sources, one at its foot and one at its top. The older source is kept.
    const auto middle_of = [](const Source& s) {
        return Point{float(s.sum[0] / s.weight), float(s.sum[1] / s.weight),
                     float(s.sum[2] / s.weight)};
    };
    for (size_t i = 0; i < sources.size(); ++i) {
        for (size_t j = i + 1; j < sources.size(); ++j) {
            Source& a = sources[i];
            Source& b = sources[j];
            if (a.count == 0 || b.count == 0 || a.texture.key != b.texture.key ||
                a.fixed_candle || b.fixed_candle) {
                continue;
            }
            const Point ma = middle_of(a), mb = middle_of(b);
            if (!Joins(mb, ma, a.frame_low, a.frame_high, nullptr) &&
                !Joins(ma, mb, b.frame_low, b.frame_high, nullptr)) {
                continue;
            }
            for (size_t axis = 0; axis < 3; ++axis) {
                a.sum[axis] += b.sum[axis];
            }
            a.weight += b.weight;
            a.frame_area += b.frame_area;
            a.frame_glow += b.frame_glow;
            a.count += b.count;
            Grow(a.frame_low, a.frame_high, b.frame_low);
            Grow(a.frame_low, a.frame_high, b.frame_high);
            a.area_avg += b.area_avg;
            a.glow_avg += b.glow_avg;
            Grow(a.anchor_low, a.anchor_high, b.anchor_low);
            Grow(a.anchor_low, a.anchor_high, b.anchor_high);
            a.told = a.told && b.told;
            sources.erase(sources.begin() + j);
            --j;
        }
    }

    for (Source& s : sources) {
        if (s.count > 0) {
            const Point middle = middle_of(s);
            if (s.fixed_candle) {
                const float x = middle[0] - s.at[0], z = middle[2] - s.at[2];
                const float dx = middle[0] - s.candle_last[0], dz = middle[2] - s.candle_last[2];
                const float across = std::hypot(x, z), step = std::hypot(dx, dz);
                const float height = std::abs(middle[1] - s.at[1]);
                const bool tier = height > 0.13f && std::abs(height - 0.32f * across) <= 0.13f;
                // Several isolated steps straight away from the anchor distinguish travel from
                // jitter and from a partial draw jumping to another candle after a gap.
                const bool outward = step >= 0.04f && step <= 0.25f &&
                                     x * dx + z * dz >= 0.95f * across * step &&
                                     across > std::hypot(s.candle_last[0] - s.at[0],
                                                         s.candle_last[2] - s.at[2]);
                const bool consecutive = s.drawn && s.sprites == 1 && s.count == 1;
                s.candle_steps = consecutive && outward && !tier ? s.candle_steps + 1 : 0;
                s.candle_last = middle;
                if (s.candle_steps >= 3 && across > 0.2f) {
                    s.fixed_candle = false;
                    s.moving = true;
                    s.steady = false;
                    s.at = middle;
                }
            }
            // The fire's box: this frame's sprites and, for a standing fire, the box kept.
            Point low = s.frame_low, high = s.frame_high;
            if (!s.fresh && !s.moving) {
                Grow(low, high, s.low);
                Grow(low, high, s.high);
            }
            // The game draws only the sprites in view, and draws a fire anew after it was out
            // of view. A fire partly out of view, or showing far less than usual, keeps what
            // was measured while it was whole. If it stays thin, it has changed and is
            // measured again.
            const bool in_view = !camera.valid || camera.Holds(low, high, EdgeIn, NearestWhole);
            const bool thin =
                in_view && s.whole_for >= Settles && s.frame_area < Thin * s.area_avg;
            s.thin_for = thin ? s.thin_for + seconds : 0.0f;
            const bool changed = s.thin_for > ThinLongest;
            if (changed) {
                s.area_avg = s.frame_area;
                s.glow_avg = s.frame_glow;
            } else if (thin) {
                ++counts.thin;
            }
            const bool whole = in_view && (!thin || changed);
            const bool held = !whole && !s.moving && s.whole_for >= Settles;
            // Extent of the flames this frame.
            const float spread = 0.5f * Distance(s.frame_low, s.frame_high);
            const float sprite = std::sqrt(s.frame_area / float(s.count));
            const float width = std::max(s.frame_high[0] - s.frame_low[0],
                                         s.frame_high[2] - s.frame_low[2]) +
                                0.5f * sprite;
            const float height = s.frame_high[1] - s.frame_low[1] + 0.5f * sprite;
            const float size = SizeOf(s.frame_low, s.frame_high, s.frame_area, s.count);
            // A steady source returning to view restarts from its first sprite.
            if (s.steady && s.undrawn >= UnseenOnScreen) {
                s.regrow = Regrows;
            }
            const bool regrowing = s.regrow > 0.0f;
            s.regrow = std::max(s.regrow - seconds, 0.0f);
            if (s.fresh) {
                if (!s.fixed_candle) {
                    s.at = middle;
                }
                s.anchor_low = s.frame_low;
                s.anchor_high = s.frame_high;
                s.spread = spread;
                s.area_avg = s.frame_area;
                s.glow_avg = s.frame_glow;
                s.width = width;
                s.height = height;
                s.size = size;
                s.flicker = 1.0f;
            } else if (regrowing) {
                s.flicker += (1.0f - s.flicker) * (1.0f - std::exp(-seconds / FlickerFollows));
            } else {
                if (!held) {
                    // Follow the centre slowly for a standing fire, so its shadows stay
                    // still, and quickly for a moving one.
                    const float follow = s.moving ? 0.6f : s.steady ? 0.05f : 0.2f;
                    if (!s.fixed_candle) {
                        for (size_t axis = 0; axis < 3; ++axis) {
                            s.at[axis] += (middle[axis] - s.at[axis]) * follow;
                        }
                    }
                    s.spread += (spread - s.spread) * 0.2f;
                }
                if (whole) {
                    // Averages: the mean of all frames while the source is younger than
                    // AverageOver, then a moving average over AverageOver seconds.
                    const float rate = std::min(
                        seconds / std::clamp(s.drawn_for + seconds, seconds, AverageOver), 1.0f);
                    s.area_avg += (s.frame_area - s.area_avg) * rate;
                    s.glow_avg += (s.frame_glow - s.glow_avg) * rate;
                    s.width += (width - s.width) * rate;
                    s.height += (height - s.height) * rate;
                    s.size += (size - s.size) * rate;
                } else if (!held) {
                    // Never measured whole: the most seen so far.
                    s.area_avg = std::max(s.area_avg, s.frame_area);
                    s.glow_avg = std::max(s.glow_avg, s.frame_glow);
                    s.width = std::max(s.width, width);
                    s.height = std::max(s.height, height);
                    s.size = std::max(s.size, size);
                }
                float flicker = 1.0f;
                if (whole) {
                    s.part_avg = 0.0f;
                    // A fire not yet measured has no average to flicker around.
                    if (s.whole_for >= Settles && s.glow_avg > 1e-6f) {
                        flicker = std::clamp(s.frame_glow / s.glow_avg, FlickerLow, FlickerHigh);
                    }
                } else {
                    // Part of the fire: the brightness per area of the sprites in view
                    // against its own average, weighted by the share of the fire drawn.
                    const float per_area = s.frame_glow / s.frame_area;
                    s.part_avg = s.part_avg > 0.0f
                                     ? s.part_avg + (per_area - s.part_avg) *
                                                        std::min(seconds / AverageOver, 1.0f)
                                     : per_area;
                    if (s.part_avg > 1e-6f && s.area_avg > 1e-6f) {
                        const float ratio =
                            std::clamp(per_area / s.part_avg, FlickerLow, FlickerHigh);
                        const float share = std::min(s.frame_area / s.area_avg, 1.0f);
                        flicker = 1.0f + (ratio - 1.0f) * share;
                    }
                }
                s.flicker += (flicker - s.flicker) * (1.0f - std::exp(-seconds / FlickerFollows));
            }
            if (s.fresh || s.moving) {
                s.low = s.frame_low;
                s.high = s.frame_high;
            } else {
                const float shrink =
                    whole && !regrowing ? std::min(seconds / AverageOver, 1.0f) : 0.0f;
                for (size_t axis = 0; axis < 3; ++axis) {
                    s.low[axis] = low[axis] + (s.frame_low[axis] - low[axis]) * shrink;
                    s.high[axis] = high[axis] + (s.frame_high[axis] - high[axis]) * shrink;
                }
            }
            s.whole = whole;
            if (whole && !regrowing) {
                s.whole_for += seconds;
            }
            s.seen = true;
            s.measured = !s.moving && s.whole_for >= Settles;
            s.fresh = false;
            s.area = s.frame_area;
            s.glow = s.frame_glow;
            s.sprites = s.count;
            s.drawn = true;
            s.undrawn = 0;
            s.unseen_on_screen = 0;
            s.drawn_for += seconds;
            // The anchor box grows while the source settles. Afterwards, sprites that stay
            // outside it mean the source is moving.
            if (s.drawn_for < Settles) {
                Grow(s.anchor_low, s.anchor_high, s.frame_low);
                Grow(s.anchor_low, s.anchor_high, s.frame_high);
            } else if (!s.moving && !s.fixed_candle) {
                const bool outside_anchor =
                    Gap(s.frame_low, s.frame_high, s.anchor_low, s.anchor_high) > Moved;
                s.away = outside_anchor ? s.away + 1 : 0;
                if (s.away >= MovedFrames) {
                    s.moving = true;
                    s.steady = false;
                }
            }
            if (!s.moving && s.drawn_for >= Lasting) {
                s.steady = true;
            }
            s.fade = s.fixed_candle ? 1.0f : std::min(s.fade + 0.25f, 1.0f);
        } else {
            s.drawn = false;
            ++s.undrawn;
            s.flicker += (1.0f - s.flicker) * 0.1f;
            // The game does not draw off-screen sprites, so a steady source stays lit
            // until its position is on screen, near, and still not drawn.
            if (s.steady && !s.fixed_candle && camera.valid) {
                const Camera::Seen seen = camera.Look(s.at);
                const bool on_screen = seen.front && std::abs(seen.x) < EdgeIn &&
                                       std::abs(seen.y) < EdgeIn &&
                                       seen.distance < (s.seen ? Near : PlacedNear);
                s.unseen_on_screen = on_screen ? s.unseen_on_screen + 1 : 0;
                if (s.unseen_on_screen >= UnseenOnScreen) {
                    s.steady = false;
                    ++counts.put_out;
                    if (put_out.size() < SourcesMost) {
                        put_out.push_back({s.texture.key, s.at, s.seen});
                    }
                    std::printf("RT sprite lights: source %u of texture %016llx at (%.2f %.2f "
                                "%.2f) put out: on screen %.1f m from the camera and not drawn "
                                "for %u frames; %s\n",
                                s.id, static_cast<unsigned long long>(s.texture.key), s.at[0],
                                s.at[1], s.at[2], seen.distance, UnseenOnScreen,
                                s.seen ? "the game drew it before"
                                       : "lit ahead of its sprites, never drawn");
                    if (gone.size() < SourcesMost) {
                        gone.push_back({s.texture.key, s.at, clock});
                    }
                }
            }
            if (!s.steady && !s.fixed_candle) {
                s.fade = std::max(s.fade - 1.0f / float(FadeFrames), 0.0f);
            }
        }
        s.age += seconds;
        s.sum = {};
        s.weight = 0.0;
        s.count = 0;
        s.frame_area = 0.0f;
        s.frame_glow = 0.0f;
    }
    counts.faded += u32(std::erase_if(sources, [](const Source& s) {
        return !s.drawn && !s.steady && !s.fixed_candle && s.fade <= 0.0f;
    }));
    if (camera.valid) {
        std::erase_if(sources, [&](const Source& s) {
            return ((s.placed && !s.seen) || (s.fixed_candle && !s.drawn)) &&
                   camera.Look(s.at).distance > PlacedFar;
        });
    }
}

std::optional<RtSpriteLights::Picked> RtSpriteLights::Pick(u64 key, const Camera& camera,
                                                           float u, float v) const {
    const auto drawn = std::ranges::find(frame, key, [](const Drawn& d) { return d.texture.key; });
    if (!camera.valid || drawn == frame.end() || drawn->last.empty()) {
        return std::nullopt;
    }
    // Compare in view-space units so horizontal and vertical offsets weigh the same.
    const float x = 2.0f * u - 1.0f, y = 1.0f - 2.0f * v;
    const Sprite* nearest = nullptr;
    float nearest_off = 0.0f;
    for (const Sprite& sprite : drawn->last) {
        const Camera::Seen seen = camera.Look(sprite.at);
        if (!seen.front) {
            continue;
        }
        const float off = std::hypot((seen.x - x) / std::max(std::abs(camera.scale_x), 1e-3f),
                                     (seen.y - y) / std::max(std::abs(camera.scale_y), 1e-3f));
        if (!nearest || off < nearest_off) {
            nearest = &sprite;
            nearest_off = off;
        }
    }
    if (!nearest) {
        return std::nullopt;
    }
    // The source that sprite belongs to, if any.
    const Source* source = nullptr;
    float source_across = 0.0f;
    for (const Source& s : sources) {
        float across = 0.0f;
        if (s.texture.key == key &&
            JoinsSource(drawn->texture, nearest->at, s, s.low, s.high, across) &&
            (!source || across < source_across)) {
            source = &s;
            source_across = across;
        }
    }
    if (source) {
        return Picked{source->at,   source->low,     source->high, source->spread,
                      source->size, source->sprites, source->id, source->fixed_candle};
    }
    // Otherwise (the texture is not marked yet) cluster the sprites around it, growing
    // the cluster until no more join.
    Picked picked{nearest->at, nearest->at, nearest->at, 0.0f, 0.0f, 1, 0, false};
    const bool candle = CandleTexture(drawn->texture);
    float area = 0.0f;
    for (int pass = 0; pass < 8; ++pass) {
        Point low = nearest->at, high = nearest->at;
        std::array<double, 3> sum{};
        u32 members = 0;
        area = 0.0f;
        for (const Sprite& sprite : drawn->last) {
            float across = 0.0f;
            if (candle ? !JoinsCandle(sprite.at, nearest->at, across)
                       : !Joins(sprite.at, picked.at, picked.low, picked.high, nullptr)) {
                continue;
            }
            area += sprite.size > 0.0f ? sprite.size * sprite.size : 0.01f;
            Grow(low, high, sprite.at);
            for (size_t axis = 0; axis < 3; ++axis) {
                sum[axis] += sprite.at[axis];
            }
            ++members;
        }
        if (members == 0) {
            break;
        }
        const bool same = members == picked.sprites && pass > 0;
        picked.at = {float(sum[0] / members), float(sum[1] / members), float(sum[2] / members)};
        picked.low = low;
        picked.high = high;
        picked.sprites = members;
        if (same) {
            break;
        }
    }
    picked.spread = 0.5f * Distance(picked.low, picked.high);
    picked.size = SizeOf(picked.low, picked.high, area, picked.sprites);
    return picked;
}

void RtSpriteLights::Forget() {
    sources.clear();
    put_out.clear();
    gone.clear();
    for (Drawn& drawn : frame) {
        drawn.sprites.clear();
        drawn.last.clear();
    }
}

} // namespace Vulkan
