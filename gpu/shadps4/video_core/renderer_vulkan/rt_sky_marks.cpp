// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_sky_marks.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "bbport_settings.h"
#include "video_core/renderer_vulkan/rt_sun_marks.h"

namespace Vulkan {

namespace {

/// The sky for the log: brightness, gains, colour.
void Describe(const RtSkyMarks::Sky& s, char* out, size_t size) {
    char colour[64];
    if (s.colour_set) {
        std::snprintf(colour, sizeof(colour), "colour %.2f %.2f %.2f", s.colour[0], s.colour[1],
                      s.colour[2]);
    } else {
        std::snprintf(colour, sizeof(colour), "the game's colour");
    }
    std::snprintf(out, size, "brightness %.2f, horizon %.2f, overhead %.2f, %s", s.brightness,
                  s.horizon, s.overhead, colour);
}

} // namespace

RtSkyMarks::RtSkyMarks(RtAreaSettings& store_) : store{store_} {
    for (auto& a : store.Areas()) {
        for (auto& mark : a.skies) {
            Clamp(mark.sky);
        }
    }
    BbSettings::Get().rt_sky_count = int(Count());
}

size_t RtSkyMarks::Count() const {
    size_t count = 0;
    for (const auto& a : store.Areas()) {
        count += a.skies.size();
    }
    return count;
}

RtSkyMarks::Mark* RtSkyMarks::In(RtAreaSettings::Area* record,
                                 const std::array<float, 2>& game) {
    if (!record) {
        return nullptr;
    }
    for (auto& mark : record->skies) {
        if (RtAreaSettings::SameVector(mark.game_azimuth, mark.game_elevation, game[0], game[1])) {
            return &mark;
        }
    }
    return nullptr;
}

RtSkyMarks::Mark* RtSkyMarks::Find(const std::array<float, 2>& game) {
    Mark* mark = In(store.Find(area, time), game);
    if (!mark && time != RtAreaSettings::AnyTime) {
        mark = In(store.Find(area), game);
    }
    return mark;
}

void RtSkyMarks::Clamp(Sky& sky) {
    for (float& c : sky.colour) {
        c = std::clamp(c, 0.0f, 1.0f);
    }
    sky.brightness = std::clamp(sky.brightness, 0.0f, MaxGain);
    sky.horizon = std::clamp(sky.horizon, 0.0f, MaxGain);
    sky.overhead = std::clamp(sky.overhead, 0.0f, MaxGain);
}

RtSkyMarks::Sky RtSkyMarks::Apply(u32 map, int map_time, const std::array<float, 3>& game,
                                  const std::array<float, 3>& game_colour) {
    auto& settings = BbSettings::Get();
    const auto game_angles = RtSunMarks::Angles(game);
    if (map != 0) {
        area = map;
        time = map_time;
    }
    Mark* mark = Find(game_angles);
    // 1 the edit values live, 2 the edit values saved, 3 the colour back to the game's (saved),
    // 4 the area's mark removed. Nothing to key a mark on before the first area is known.
    if (const int action = settings.rt_sky_action.exchange(0); action != 0 && area != 0) {
        const std::string name = RtAreaSettings::Name(area, time);
        if (action == 4) {
            if (mark) {
                std::printf("RT sky: %s's sky mark removed (the game's vector az %.1f el "
                            "%.1f): the game's sky\n",
                            name.c_str(), mark->game_azimuth, mark->game_elevation);
                // Remove both this time of day's mark and the area's for every time of day,
                // so the game's sky is used as the menu asked.
                for (const int layer : {time, RtAreaSettings::AnyTime}) {
                    if (auto* record = store.Find(area, layer)) {
                        std::erase_if(record->skies, [&](const Mark& m) {
                            return RtAreaSettings::SameVector(m.game_azimuth, m.game_elevation,
                                                              game_angles[0], game_angles[1]);
                        });
                    }
                }
                mark = nullptr;
                store.Save();
            }
        } else {
            // An edit goes to this time of day's own mark, which starts as a copy of the mark
            // in use (the area's for every time of day, if that is the one).
            Mark* own = In(store.Find(area, time), game_angles);
            if (!own) {
                Mark start{.game_azimuth = game_angles[0], .game_elevation = game_angles[1]};
                if (mark) {
                    start = *mark;
                }
                auto& record = store.Ensure(area, time);
                record.skies.push_back(start);
                own = &record.skies.back();
            }
            mark = own;
            Sky& sky = mark->sky;
            if (action == 3) {
                sky.colour_set = false;
            } else {
                sky.colour = {settings.rt_sky_edit_r.load(), settings.rt_sky_edit_g.load(),
                              settings.rt_sky_edit_b.load()};
                sky.colour_set = settings.rt_sky_edit_colour_set != 0;
                sky.brightness = settings.rt_sky_edit_brightness;
                sky.horizon = settings.rt_sky_edit_horizon;
                sky.overhead = settings.rt_sky_edit_overhead;
                Clamp(sky);
            }
            if (action != 1) {
                char text[160];
                Describe(sky, text, sizeof(text));
                std::printf("RT sky: %s's sky saved (the game's vector az %.1f el %.1f): %s\n",
                            name.c_str(), mark->game_azimuth, mark->game_elevation, text);
                store.Save();
                mark = Find(game_angles); // the store's records moved
            }
        }
    }
    const Sky result = mark ? mark->sky : Sky{};
    LogChange(game_angles, mark);
    settings.rt_sky_map = int(area);
    settings.rt_sky_marked = mark != nullptr;
    settings.rt_sky_count = int(Count());
    settings.rt_sky_colour_set = result.colour_set;
    const auto& colour = result.colour_set ? result.colour : game_colour;
    settings.rt_sky_r = colour[0];
    settings.rt_sky_g = colour[1];
    settings.rt_sky_b = colour[2];
    settings.rt_sky_brightness = result.brightness;
    settings.rt_sky_horizon = result.horizon;
    settings.rt_sky_overhead = result.overhead;
    return result;
}

void RtSkyMarks::LogChange(const std::array<float, 2>& game, const Mark* mark) {
    const bool marked = mark != nullptr;
    if (log_lines >= 300 ||
        (marked == logged_marked && area == logged_area && time == logged_time &&
         RtAreaSettings::SameVector(game[0], game[1], logged_game[0], logged_game[1]))) {
        return;
    }
    logged_game = game;
    logged_area = area;
    logged_time = time;
    logged_marked = marked;
    ++log_lines;
    const std::string name = RtAreaSettings::Name(area, time);
    if (marked) {
        char text[160];
        Describe(mark->sky, text, sizeof(text));
        std::printf("RT sky: %s, the game's vector az %.1f el %.1f -> the area's sky mark: %s\n",
                    name.c_str(), game[0], game[1], text);
    } else {
        std::printf("RT sky: %s, the game's vector az %.1f el %.1f -> the game's sky\n",
                    name.c_str(), game[0], game[1]);
    }
}

} // namespace Vulkan
