// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <cassert>

#include "video_core/renderer_vulkan/rt_sprite_lights.h"

namespace {

using Lights = Vulkan::RtSpriteLights;

constexpr Lights::Texture Candle{0xa8538732a2a020b5ULL, 128, 64};
constexpr Lights::Texture OtherFire{0x1, 128, 64};
constexpr Lights::Texture OtherSize{Candle.key, 64, 64};
constexpr Lights::Point OuterWall{-454.26f, 1599.23f, -837.60f};
constexpr Lights::Point InnerRow{-465.96f, 1598.54f, -835.16f};
constexpr Lights::Point OutsideRows{-454.26f, 1589.23f, -837.60f};
constexpr u32 Room = 3500, OtherArea = 3600;
constexpr float FrameSeconds = 1.0f / 32.0f;
constexpr u32 Missing = Lights::UnseenOnScreen;

Lights::Camera CameraAt(const Lights::Point& candle, float distance) {
    return {
        .to_view = {1, 0, 0, -candle[0], 0, 1, 0, -candle[1], 0, 0, 1,
                    -candle[2] - distance},
        .valid = true,
    };
}

void Observe(Lights& lights, const Lights::Texture& texture, const Lights::Point& at,
             bool marked = true, float size = 0.1f) {
    const std::array sizes{size};
    lights.Observe(texture, marked, std::span{&at, 1}, sizes);
    lights.EndFrame(CameraAt(at, 10.0f), FrameSeconds);
}

void Skip(Lights& lights, const Lights::Camera& camera, u32 frames) {
    for (u32 i = 0; i < frames; ++i) {
        lights.EndFrame(camera, FrameSeconds);
    }
}

const Lights::Source& OnlySource(Lights& lights) {
    assert(lights.Sources().size() == 1);
    return lights.Sources().front();
}

void ExpectHeld(Lights& lights, u32 id, bool drawn) {
    const auto& source = OnlySource(lights);
    assert(source.fixed_candle && source.seen && source.drawn == drawn);
    assert(source.fade == 1.0f && source.id == id);
    assert(lights.TakePutOut().empty());
}

void CandleHoldsThroughMissingDraws(const Lights::Point& at, u32 area = Room) {
    Lights lights;
    lights.SetArea(area);
    // A single real draw lights the candle fully. Its sprite can disappear at both distances.
    Observe(lights, Candle, at);
    const u32 id = OnlySource(lights).id;
    ExpectHeld(lights, id, true);
    Skip(lights, CameraAt(at, 10.0f), 4 * Missing);
    ExpectHeld(lights, id, false);
    Observe(lights, Candle, at, true, 0.02f);
    ExpectHeld(lights, id, true);
    Skip(lights, CameraAt(at, 40.0f), 4 * Missing);
    ExpectHeld(lights, id, false);
    Skip(lights, CameraAt(at, -10.0f), 4 * Missing);
    ExpectHeld(lights, id, false);
    Observe(lights, Candle, at);
    ExpectHeld(lights, id, true);
}

Lights::Point RotateAndTranslate(const Lights::Point& p) {
    return {p[2] + 820.0f, p[1] - 1580.0f, -p[0] - 470.0f};
}

void AdjacentCandlesReturnIndependently(bool rotated) {
    Lights lights;
    lights.SetArea(rotated ? OtherArea : Room);
    auto first = OuterWall;
    auto neighbor = first;
    neighbor[0] -= 1.55f;
    if (rotated) {
        first = RotateAndTranslate(first);
        neighbor = RotateAndTranslate(neighbor);
    }
    Observe(lights, Candle, first);
    const u32 first_id = OnlySource(lights).id;
    Observe(lights, Candle, neighbor);
    assert(lights.Sources().size() == 2);
    const u32 second_id = lights.Sources()[1].id;
    assert(first_id != second_id);
    assert(lights.Sources()[0].at == first && lights.Sources()[1].at == neighbor);
    Skip(lights, CameraAt(first, 10.0f), 4 * Missing);

    // Slightly shifted sprites return separately, without moving either light.
    auto first_return = first;
    first_return[rotated ? 2 : 0] += rotated ? 0.1f : -0.1f;
    Observe(lights, Candle, first_return);
    assert(lights.Sources().size() == 2);
    assert(lights.Sources()[0].drawn && !lights.Sources()[1].drawn);
    auto second_return = neighbor;
    second_return[rotated ? 2 : 0] += rotated ? -0.1f : 0.1f;
    Observe(lights, Candle, second_return);
    assert(lights.Sources().size() == 2);
    const auto sources = lights.Sources();
    assert(!sources[0].drawn && sources[1].drawn);
    assert(sources[0].fixed_candle && sources[1].fixed_candle);
    assert(sources[0].id == first_id && sources[1].id == second_id);
    assert(sources[0].at == first && sources[1].at == neighbor);
}

void CandelabrumKeepsOneLight(bool rotated) {
    Lights::Point a{-488.23f, 1598.30f, -813.84f};
    Lights::Point b{-486.74f, 1598.80f, -813.41f};
    Lights::Point neighbor{-490.13f, 1598.30f, -813.84f};
    std::array full{
        b, Lights::Point{-487.04f, 1598.70f, -813.50f},
        Lights::Point{-487.34f, 1598.60f, -813.58f}, a,
        Lights::Point{-487.94f, 1598.40f, -813.75f},
        Lights::Point{-487.64f, 1598.50f, -813.67f},
    };

    if (rotated) {
        a = RotateAndTranslate(a);
        b = RotateAndTranslate(b);
        neighbor = RotateAndTranslate(neighbor);
        for (auto& flame : full) {
            flame = RotateAndTranslate(flame);
        }
    }

    Lights lights;
    lights.SetArea(rotated ? OtherArea : Room);
    const auto camera = CameraAt(a, 10.0f);
    const auto draw = [&](std::span<const Lights::Point> points) {
        constexpr std::array sizes{0.1f, 0.1f, 0.1f, 0.1f, 0.1f, 0.1f};
        lights.Observe(Candle, true, points, std::span{sizes}.first(points.size()));
        lights.EndFrame(camera, FrameSeconds);
    };

    draw(std::array<Lights::Point, 1>{b});
    const u32 id = OnlySource(lights).id;
    assert(lights.TakeCounts().started == 1);
    // Either end can be the only visible flame as the camera turns.
    draw(std::array{a, b});
    ExpectHeld(lights, id, true);
    draw(full);
    ExpectHeld(lights, id, true);
    for (u32 frame = 0; frame < 2 * Missing; ++frame) {
        draw(std::array<Lights::Point, 1>{a});
        ExpectHeld(lights, id, true);
        assert(OnlySource(lights).at == b);
    }
    const auto picked = lights.Pick(Candle.key, camera, 0.5f, 0.5f);
    assert(picked && picked->source == id);
    assert(lights.TakeCounts().started == 0);

    draw(std::array{neighbor, a});
    assert(lights.Sources().size() == 2);
    const u32 neighbor_id = lights.Sources()[1].id;
    assert(neighbor_id != id && lights.TakeCounts().started == 1);
    Skip(lights, CameraAt(a, -10.0f), 4 * Missing);
    draw(std::array{b, neighbor, a});
    const auto sources = lights.Sources();
    assert(sources.size() == 2);
    assert(sources[0].id == id && sources[0].at == b);
    assert(sources[1].id == neighbor_id && sources[1].at == neighbor);
    for (const auto& source : sources) {
        assert(source.fixed_candle && source.drawn && source.fade == 1.0f);
    }
    assert(lights.TakeCounts().started == 0);
}

void VerticallyMovingCandleReleasesLight() {
    Lights lights;
    lights.SetArea(Room);
    Observe(lights, Candle, OuterWall);
    const u32 id = OnlySource(lights).id;
    auto above_row = OuterWall;
    above_row[1] += 0.4f;
    Observe(lights, Candle, above_row);
    const auto& source = OnlySource(lights);
    assert(source.drawn && source.id == id && !source.fixed_candle);
    Skip(lights, CameraAt(OuterWall, 10.0f), Lights::FadeFrames + 1);
    assert(lights.Sources().empty());
}

void SidewaysMovingCandleReleasesLight() {
    Lights lights;
    lights.SetArea(OtherArea);
    auto position = RotateAndTranslate(OuterWall);
    Observe(lights, Candle, position);
    const u32 id = OnlySource(lights).id;
    for (u32 frame = 0; frame < 30; ++frame) {
        position[0] += 0.10f;
        Observe(lights, Candle, position);
        const auto& source = OnlySource(lights);
        assert(source.id == id && source.drawn);
    }
    const auto& source = OnlySource(lights);
    assert(source.moving && !source.fixed_candle);
    assert(source.at[0] > position[0] - 0.20f);
    Skip(lights, CameraAt(position, 10.0f), Lights::FadeFrames + 1);
    assert(lights.Sources().empty());
}

void StationaryCandleIgnoresAlternatingJitter() {
    Lights lights;
    lights.SetArea(OtherArea);
    const auto anchor = RotateAndTranslate(OuterWall);
    Observe(lights, Candle, anchor);
    const u32 id = OnlySource(lights).id;
    for (u32 frame = 0; frame < 30; ++frame) {
        auto jittered = anchor;
        jittered[0] += frame % 2 == 0 ? 0.10f : -0.10f;
        Observe(lights, Candle, jittered);
        ExpectHeld(lights, id, true);
        assert(OnlySource(lights).at == anchor);
    }
    Skip(lights, CameraAt(anchor, 10.0f), Lights::FadeFrames + 1);
    ExpectHeld(lights, id, false);
}

void ExpectOrdinaryExpiry(Lights& lights, const Lights::Texture& texture,
                          const Lights::Point& at, bool seen) {
    const auto camera = CameraAt(at, 10.0f);
    Skip(lights, camera, Missing - 1);
    const auto& source = OnlySource(lights);
    assert(!source.fixed_candle && source.fade == 1.0f);
    assert(lights.TakePutOut().empty());
    Skip(lights, camera, 1);
    const auto events = lights.TakePutOut();
    assert(events.size() == 1);
    assert(events.front().key == texture.key && events.front().seen == seen);
    assert(OnlySource(lights).fade < 1.0f);
    Skip(lights, camera, Lights::FadeFrames);
    assert(lights.Sources().empty());
}

void OrdinarySourceExpires(const Lights::Texture& texture, const Lights::Point& at,
                           u32 area) {
    Lights lights;
    lights.SetArea(area);
    for (u32 i = 0; i < 96; ++i) {
        Observe(lights, texture, at);
    }
    assert(OnlySource(lights).steady);
    ExpectOrdinaryExpiry(lights, texture, at, true);
}

void PlacementNeedsARealDraw() {
    Lights lights;
    lights.SetArea(Room);
    const bool placed = lights.Place(Candle, OuterWall, 0.1f, 0.1f, 0.1f, 0.01f, 0.01f);
    assert(placed);
    assert(!OnlySource(lights).seen);
    ExpectOrdinaryExpiry(lights, Candle, OuterWall, false);

    const bool replaced = lights.Place(Candle, OuterWall, 0.1f, 0.1f, 0.1f, 0.01f, 0.01f);
    assert(replaced);
    const u32 id = OnlySource(lights).id;
    Observe(lights, Candle, OuterWall);
    ExpectHeld(lights, id, true);
    Skip(lights, CameraAt(OuterWall, 10.0f), 4 * Missing);
    ExpectHeld(lights, id, false);
}

void UnmarkedDrawDoesNotCreateALight() {
    Lights lights;
    lights.SetArea(Room);
    Observe(lights, Candle, OuterWall, false);
    assert(lights.Sources().empty());
}

void HeldCandleResets() {
    const auto camera = CameraAt(OuterWall, 10.0f);
    Lights lights;
    lights.SetArea(Room);
    Observe(lights, Candle, OuterWall);
    Skip(lights, CameraAt(OuterWall, 81.0f), 1);
    assert(lights.Sources().empty());

    Observe(lights, Candle, OuterWall);
    Observe(lights, OtherFire, OuterWall);
    assert(lights.Sources().size() == 2);
    const u32 other_id = lights.Sources()[1].id;
    assert(lights.Pick(Candle.key, camera, 0.5f, 0.5f));
    constexpr std::array sizes{0.1f};
    lights.Observe(Candle, true, std::span{&OuterWall, 1}, sizes);
    lights.SetArea(OtherArea);
    assert(!lights.Pick(Candle.key, camera, 0.5f, 0.5f));
    lights.EndFrame(camera, FrameSeconds);
    assert(OnlySource(lights).id == other_id);
    lights.Forget();

    lights.SetArea(Room);
    Observe(lights, Candle, OuterWall);
    const u32 id = OnlySource(lights).id;
    lights.Forget();
    assert(lights.Sources().empty());
    Observe(lights, Candle, OuterWall);
    assert(OnlySource(lights).id != id);
}

void HeldCandlesMakeRoomForObservedFire() {
    Lights lights;
    lights.SetArea(OtherArea);
    std::array<Lights::Point, Lights::SourcesMost> candles;
    std::array<float, Lights::SourcesMost> sizes;
    sizes.fill(0.1f);
    for (u32 i = 0; i < candles.size(); ++i) {
        candles[i] = {float(i % 16) * 3.0f, float(i / 16) * 3.0f, 0.0f};
    }
    lights.Observe(Candle, true, candles, sizes);
    lights.EndFrame(CameraAt(candles.front(), 10.0f), FrameSeconds);
    assert(lights.Sources().size() == Lights::SourcesMost);
    assert(std::ranges::all_of(lights.Sources(), [](const auto& s) {
        return s.fixed_candle && s.drawn;
    }));
    lights.EndFrame(CameraAt(candles.front(), 10.0f), FrameSeconds);
    Observe(lights, OtherFire, candles.front());
    assert(lights.Sources().size() == Lights::SourcesMost);
    assert(std::ranges::count_if(lights.Sources(), [](const auto& s) {
        return s.texture.key == OtherFire.key && s.drawn;
    }) == 1);
}

} // namespace

int main() {
    CandleHoldsThroughMissingDraws(OuterWall);
    CandleHoldsThroughMissingDraws(InnerRow);
    CandleHoldsThroughMissingDraws(OutsideRows);
    CandleHoldsThroughMissingDraws(RotateAndTranslate(OuterWall), OtherArea);
    AdjacentCandlesReturnIndependently(false);
    AdjacentCandlesReturnIndependently(true);
    CandelabrumKeepsOneLight(false);
    CandelabrumKeepsOneLight(true);
    VerticallyMovingCandleReleasesLight();
    SidewaysMovingCandleReleasesLight();
    StationaryCandleIgnoresAlternatingJitter();
    PlacementNeedsARealDraw();
    OrdinarySourceExpires(OtherFire, OuterWall, Room);
    OrdinarySourceExpires(OtherSize, OuterWall, Room);
    UnmarkedDrawDoesNotCreateALight();
    HeldCandleResets();
    HeldCandlesMakeRoomForObservedFire();
}
