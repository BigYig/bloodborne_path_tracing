// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_sprite_bursts.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace Vulkan {

namespace {

float Distance(const RtSpriteBursts::Point& a, const RtSpriteBursts::Point& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

} // namespace

void RtSpriteBursts::Box::Take(const Point& p) {
    for (size_t axis = 0; axis < 3; ++axis) {
        low[axis] = std::min(low[axis], p[axis]);
        high[axis] = std::max(high[axis], p[axis]);
    }
}

float RtSpriteBursts::Box::Apart(const Point& p) const {
    Point off{};
    for (size_t axis = 0; axis < 3; ++axis) {
        off[axis] = std::max({low[axis] - p[axis], p[axis] - high[axis], 0.0f});
    }
    return std::hypot(off[0], off[1], off[2]);
}

RtSpriteBursts::Point RtSpriteBursts::Box::Middle() const {
    return {0.5f * (low[0] + high[0]), 0.5f * (low[1] + high[1]), 0.5f * (low[2] + high[2])};
}

float RtSpriteBursts::Box::Spread() const {
    return 0.5f * std::max({high[0] - low[0], high[1] - low[1], high[2] - low[2]});
}

float RtSpriteBursts::Radius(const Box& box, float size) {
    return box.Spread() + 0.5f * size;
}

void RtSpriteBursts::Observe(const Texture& texture, bool marked,
                             std::span<const Point> positions, std::span<const float> sizes) {
    if (texture.key == 0 || positions.empty()) {
        return;
    }
    auto drawn = std::ranges::find(frame, texture.key,
                                   [](const Drawn& d) { return d.texture.key; });
    if (drawn == frame.end()) {
        frame.push_back({.texture = texture});
        drawn = frame.end() - 1;
    }
    drawn->marked = marked;
    for (size_t i = 0; i < positions.size(); ++i) {
        const Point& at = positions[i];
        if (!std::isfinite(at[0]) || !std::isfinite(at[1]) || !std::isfinite(at[2])) {
            continue;
        }
        const float size = i < sizes.size() ? sizes[i] : 0.0f;
        drawn->sprites.push_back(
            {at, std::isfinite(size) && size >= SmallestSize && size <= LargestSize ? size : 0.0f});
    }
}

void RtSpriteBursts::Gather(const Drawn& drawn, const Point& eye) {
    for (const Sprite& sprite : drawn.sprites) {
        const float away = Distance(sprite.at, eye);
        if (away > Reach) {
            continue;
        }
        // The burst of this texture whose sprites it is nearest to.
        Burst* own = nullptr;
        float nearest = Join;
        for (Burst& burst : bursts) {
            if (burst.texture.key != drawn.texture.key) {
                continue;
            }
            const float apart = burst.box.Apart(sprite.at);
            if (apart <= nearest) {
                nearest = apart;
                own = &burst;
            }
        }
        if (!own) {
            bursts.push_back({.id = next_id++,
                              .texture = drawn.texture,
                              .box = {sprite.at, sprite.at},
                              .first = sprite.at,
                              .distance = away,
                              .fresh = true});
            own = &bursts.back();
            own->steady = std::ranges::any_of(steady, [&](const Steady& source) {
                return source.key == drawn.texture.key &&
                       Distance(source.at, sprite.at) <= source.radius + Join;
            });
            if (own->steady && drawn.marked) {
                ++counts.at_steady;
            }
        }
        if (own->sprites == 0) {
            own->next = {sprite.at, sprite.at};
        } else {
            own->next.Take(sprite.at);
        }
        if (own->fresh) {
            // In its first frame it has no sprites of a frame before: this frame's so far.
            own->box = own->next;
        }
        ++own->sprites;
        own->size = std::max(own->size, sprite.size);
        own->marked = drawn.marked;
    }
}

std::span<const RtSpriteBursts::Punch> RtSpriteBursts::EndFrame(const Point& eye,
                                                                float seconds) {
    punches.clear();
    for (Drawn& drawn : frame) {
        if (!drawn.sprites.empty()) {
            Gather(drawn, eye);
            drawn.sprites.clear();
        }
    }
    for (Burst& burst : bursts) {
        if (!burst.fresh) {
            burst.age += seconds;
        }
        if (burst.sprites == 0) {
            ++burst.undrawn;
            continue;
        }
        burst.box = burst.next;
        burst.undrawn = 0;
        burst.lived = burst.age;
        const float radius = Radius(burst.box, burst.size);
        const float count = float(burst.sprites);
        bool wave = false;
        if (burst.fresh) {
            burst.first_radius = radius;
            burst.lately = count;
        } else {
            // A wave (a new hit's sprites): it punches again as a new start.
            wave = burst.marked && !burst.steady && burst.age - burst.wave_age > GrowsFor &&
                   count >= burst.lately + std::max(float(WaveMore),
                                                    (WaveShare - 1.0f) * burst.lately);
            burst.lately = count < burst.lately
                               ? count
                               : burst.lately + (count - burst.lately) *
                                                    (1.0f - std::exp(-seconds / WaveEase));
            if (wave) {
                burst.wave_age = burst.age;
                burst.punched = 0.0f;
                burst.lately = count;
                ++burst.waves;
                ++counts.waves;
            }
        }
        burst.most = std::max(burst.most, burst.sprites);
        burst.widest = std::max(burst.widest, radius);
        burst.largest = std::max(burst.largest, burst.size);
        if (!burst.steady && burst.waves == 0 && burst.age >= Longest) {
            // Not a burst but a steady source: sprites that start here again punch nothing.
            burst.steady = true;
            if (steady.size() >= SteadyMost) {
                steady.erase(steady.begin());
            }
            steady.push_back({burst.texture.key, burst.box.Middle(), burst.box.Spread()});
            if (burst.punched > 0.0f) {
                ++counts.stayed;
                if (lines < LinesMost) {
                    ++lines;
                    const Point at = burst.box.Middle();
                    std::printf("RT sprites: burst %u of texture %016llx at (%.2f %.2f %.2f) has "
                                "been drawn %.0f s: a steady source, no burst; it punched the fog "
                                "all the same\n",
                                burst.id, static_cast<unsigned long long>(burst.texture.key),
                                at[0], at[1], at[2], Longest);
                }
            }
        }
        if (burst.marked && !burst.steady && burst.age - burst.wave_age <= GrowsFor) {
            const float ball = std::clamp(radius, Narrowest, Widest);
            if (burst.punched <= 0.0f || ball >= Grown * burst.punched) {
                punches.push_back({.at = burst.box.Middle(),
                                   .radius = ball,
                                   .burst = burst.id,
                                   .first = burst.punched <= 0.0f,
                                   .wave = wave,
                                   .texture = burst.texture,
                                   .sprites = burst.sprites,
                                   .spread = burst.box.Spread(),
                                   .size = burst.size,
                                   .age = burst.age});
                burst.punched = ball;
                ++counts.punches;
            }
        }
        burst.sprites = 0;
        burst.size = 0.0f;
        burst.fresh = false;
    }
    std::erase_if(bursts, [&](const Burst& burst) {
        if (burst.undrawn <= Gone) {
            return false;
        }
        Ended(burst);
        return true;
    });
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(lately, [&](const Seen& seen) {
        return std::chrono::duration<float>(now - seen.ended).count() > LatelyKept;
    });
    return punches;
}

void RtSpriteBursts::Ended(const Burst& burst) {
    if (burst.steady) {
        return;
    }
    ++counts.ended;
    counts.ended_marked += burst.marked;
    auto total = std::ranges::find(totals, burst.texture.key, &Total::key);
    if (total == totals.end()) {
        totals.push_back({.key = burst.texture.key});
        total = totals.end() - 1;
    }
    ++total->bursts;
    const bool widest_yet = burst.widest > total->widest;
    total->widest = std::max(total->widest, burst.widest);
    const Seen seen{.texture = burst.texture,
                    .bursts = total->bursts,
                    .sprites = burst.most,
                    .radius = burst.widest,
                    .lasted = burst.lived,
                    .distance = burst.distance,
                    .ended = std::chrono::steady_clock::now()};
    const auto listed = std::ranges::find(lately, burst.texture.key,
                                          [](const Seen& s) { return s.texture.key; });
    if (listed != lately.end()) {
        *listed = seen;
    } else {
        lately.push_back(seen);
    }
    std::ranges::sort(lately, std::greater{}, &Seen::radius);
    if (lately.size() > LatelyMost) {
        lately.pop_back();
    }
    // Log the burst, within LinesEach and LinesMost.
    if ((burst.marked || total->bursts <= LinesEach || widest_yet) && lines < LinesMost) {
        ++lines;
        std::printf("RT sprites: burst %u of texture %016llx (%u x %u%s; its burst %u) came "
                    "and went: first seen at (%.2f %.2f %.2f), %.1f m from the camera, radius "
                    "%.2f m; at most %u sprites, radius %.2f m (its largest sprite %.2f m); "
                    "drawn over %.2f s, %u waves after its start%s\n",
                    burst.id, static_cast<unsigned long long>(burst.texture.key),
                    burst.texture.width, burst.texture.height,
                    burst.marked ? ", its bursts punch the fog" : "", total->bursts,
                    burst.first[0],
                    burst.first[1], burst.first[2], burst.distance, burst.first_radius,
                    burst.most, burst.widest, burst.largest, burst.lived, burst.waves,
                    burst.punched > 0.0f ? "; it punched the fog" : "");
    }
}

void RtSpriteBursts::Forget() {
    bursts.clear();
    steady.clear();
}

} // namespace Vulkan
