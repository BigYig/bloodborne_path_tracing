// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_sun_marks.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "bbport_settings.h"

namespace Vulkan {

namespace {

constexpr float Pi = 3.14159265f;

/// a - b in degrees, wrapped to [-180, 180).
float AngleDifference(float a, float b) {
    return std::remainder(a - b, 360.0f);
}

std::array<float, 3> Subtract(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

float Dot(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

float Length(const std::array<float, 3>& v) {
    return std::sqrt(Dot(v, v));
}

/// The angle (degrees) between a ray and the line from its origin to `point`.
float Miss(const std::array<float, 3>& origin, const std::array<float, 3>& direction,
           const std::array<float, 3>& point) {
    const auto to = Subtract(point, origin);
    const float along = Dot(to, direction);
    const float across = Length({to[0] - along * direction[0], to[1] - along * direction[1],
                                 to[2] - along * direction[2]});
    return std::atan2(across, along) * 180.0f / Pi;
}

/// The angular diameter (degrees) of a disc of this radius (m) seen from this distance (m).
float AngularSize(float radius, float distance) {
    return 2.0f * std::atan2(radius, std::max(distance, 1e-3f)) * 180.0f / Pi;
}

} // namespace

RtSunMarks::RtSunMarks(RtAreaSettings& store_) : store{store_} {
    size_t count = 0;
    for (const auto& a : store.Areas()) {
        count += a.suns.size();
    }
    BbSettings::Get().rt_sun_count = int(count);
}

std::array<float, 2> RtSunMarks::Angles(const std::array<float, 3>& d) {
    const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (length < 1e-6f) {
        return {0.0f, 0.0f};
    }
    return {std::atan2(d[2], d[0]) * 180.0f / Pi,
            std::asin(std::clamp(d[1] / length, -1.0f, 1.0f)) * 180.0f / Pi};
}

std::array<float, 3> RtSunMarks::Direction(float azimuth, float elevation) {
    const float a = azimuth * Pi / 180.0f, e = elevation * Pi / 180.0f;
    return {std::cos(e) * std::cos(a), std::sin(e), std::cos(e) * std::sin(a)};
}

RtSunMarks::Found RtSunMarks::Find(const std::array<float, 2>& game) {
    // 0 this area and time of day's, 1 the area's for every time of day, 2 another record's.
    const auto rank = [&](const RtAreaSettings::Area& a) {
        return Here(a) ? 0 : a.map == area && a.time == RtAreaSettings::AnyTime ? 1 : 2;
    };
    Found found;
    for (auto& a : store.Areas()) {
        for (auto& mark : a.suns) {
            if (RtAreaSettings::SameVector(mark.game_azimuth, mark.game_elevation, game[0],
                                           game[1]) &&
                (!found || rank(a) < rank(*found.area))) {
                found = {&a, &mark};
            }
        }
    }
    return found;
}

RtSunMarks::Found RtSunMarks::Own(const Found& found, const std::array<float, 2>& game,
                                  const std::array<float, 3>& eye) {
    if (found && Here(*found.area)) {
        return found;
    }
    Mark mark{.game_azimuth = game[0], .game_elevation = game[1]};
    if (found) {
        mark = *found.mark;
        if (found.area->map != area && found.area->map != 0) {
            if (mark.positioned) {
                const auto angles = Angles(Subtract(mark.position, eye));
                mark.azimuth = angles[0];
                mark.elevation = angles[1];
                mark.size = DiscSize(mark, eye);
            }
            mark.positioned = false;
            mark.radius = -1.0f;
            mark.readings.clear();
        }
        std::printf("RT sun: %s's mark copied for %s (the game's azimuth %.1f, elevation %.1f)\n",
                    RtAreaSettings::Name(found.area->map, found.area->time).c_str(),
                    RtAreaSettings::Name(area, time).c_str(), game[0], game[1]);
    }
    auto& record = store.Ensure(area, time); // moves the records, and `found` with them
    record.suns.push_back(std::move(mark));
    return {&record, &record.suns.back()};
}

RtSunMarks::Sun RtSunMarks::Unmarked(const std::array<float, 3>& direction) {
    Sun sun{direction, BuiltInSize, BuiltInBrightness};
    if (const auto* defaults = store.Find(0)) {
        if (defaults->sun_defaults.size >= 0.0f) {
            sun.size = defaults->sun_defaults.size;
        }
        if (defaults->sun_defaults.brightness >= 0.0f) {
            sun.brightness = defaults->sun_defaults.brightness;
        }
    }
    return sun;
}

float RtSunMarks::DiscSize(const Mark& mark, const std::array<float, 3>& eye) {
    if (mark.positioned && mark.radius >= 0.0f) {
        return AngularSize(mark.radius, Length(Subtract(mark.position, eye)));
    }
    return mark.size;
}

void RtSunMarks::MakeDefaults(const Mark& mark, const std::array<float, 3>& eye) {
    const float size = DiscSize(mark, eye);
    const float brightness = mark.brightness;
    auto& defaults = store.Ensure(0).sun_defaults; // may move the areas, and `mark` with them
    if (size >= 0.0f) {
        defaults.size = size;
    }
    if (brightness >= 0.0f) {
        defaults.brightness = brightness;
    }
    const Sun in_use = Unmarked({});
    std::printf("RT sun: the defaults (area 0): size %.2f degrees, brightness %.2f\n", in_use.size,
                in_use.brightness);
    store.Save();
}

RtSunMarks::Sun RtSunMarks::Apply(u32 map, int map_time, const std::array<float, 3>& game,
                                  const std::array<float, 3>& view,
                                  const std::array<float, 3>& eye) {
    auto& settings = BbSettings::Get();
    const auto game_angles = Angles(game);
    const auto view_angles = Angles(view);
    if (map != 0) {
        area = map;
        time = map_time;
    }
    Found found = Find(game_angles);
    if (const int action = settings.rt_sun_action.exchange(0); action != 0) {
        const std::string name = RtAreaSettings::Name(area, time);
        // 1 the pointer's direction (live), 2 the menu's angles (live), 3 remove, 4 the menu's
        // angles saved, 5 the menu's size (live), 6 the menu's size saved, 7 the live changes
        // undone (the file again), 8 saved as it is, 9 the menu's brightness (live), 10 the
        // menu's brightness saved, 11 the mark's size and brightness made the defaults.
        if (action == 11) {
            if (found) {
                MakeDefaults(*found.mark, eye);
                found = Find(game_angles);
            }
        } else if (action == 7) {
            store.Reload();
            found = Find(game_angles);
            readings.clear();
            editing = false;
            std::printf("RT sun: unsaved sun mark changes undone\n");
        } else if (action == 8) {
            if (found) {
                SolveAndSave(Own(found, game_angles, eye), game_angles, eye);
                found = Find(game_angles); // the store's records moved
            }
            readings.clear();
            editing = false;
        } else if (action == 9 || action == 10) {
            const bool marked = bool(found);
            found = Own(found, game_angles, eye);
            if (!marked) {
                // Brightness alone: a mark at the game's own direction, so only the light changes.
                found.mark->azimuth = game_angles[0];
                found.mark->elevation = game_angles[1];
            }
            Mark& mark = *found.mark;
            mark.brightness =
                std::clamp(settings.rt_sun_edit_brightness.load(), 0.0f, MaxBrightness);
            if (action == 10) {
                std::printf("RT sun: %s mark's sun light x %.2f\n", name.c_str(),
                            mark.brightness);
                store.Save();
                found = Find(game_angles); // the store's records moved
            }
        } else if (action == 5 || action == 6) {
            if (found) {
                found = Own(found, game_angles, eye);
                Mark& mark = *found.mark;
                const float degrees = std::clamp(settings.rt_sun_edit_size.load(), 0.0f, MaxSize);
                if (mark.positioned) {
                    // The slider speaks degrees as seen from here; the mark keeps the radius.
                    const float distance = Length(Subtract(mark.position, eye));
                    mark.radius = std::tan(degrees * Pi / 360.0f) * distance;
                } else {
                    mark.size = degrees;
                }
                if (action == 6) {
                    std::printf("RT sun: %s mark's disc %.2f degrees across%s\n", name.c_str(),
                                degrees, mark.positioned ? " from here" : "");
                    store.Save();
                    found = Find(game_angles); // the store's records moved
                }
            }
        } else if (action == 3) {
            // This area's marks for the vector, this time of day's and the one for every time
            // of day. Another area's mark is not this area's to remove.
            size_t removed = 0;
            for (const int layer : {time, RtAreaSettings::AnyTime}) {
                if (auto* record = store.Find(area, layer)) {
                    removed += std::erase_if(record->suns, [&](const Mark& m) {
                        return RtAreaSettings::SameVector(m.game_azimuth, m.game_elevation,
                                                          game_angles[0], game_angles[1]);
                    });
                }
            }
            if (removed != 0) {
                std::printf("RT sun: %s's mark removed (the game's azimuth %.1f, elevation "
                            "%.1f)\n",
                            name.c_str(), game_angles[0], game_angles[1]);
                store.Save();
            } else if (found) {
                std::printf("RT sun: the mark in use is %s's: not removed from %s\n",
                            RtAreaSettings::Name(found.area->map, found.area->time).c_str(),
                            name.c_str());
            }
            found = Find(game_angles);
        } else {
            const std::array<float, 2> angles =
                action == 1 ? view_angles
                            : std::array<float, 2>{settings.rt_sun_edit_az.load(),
                                                   std::clamp(settings.rt_sun_edit_el.load(),
                                                              -90.0f, 90.0f)};
            if (action == 1 || action == 2) {
                // One reading per spot: an aim at a new spot adds one, re-aiming replaces it.
                if (readings.empty() || Length(Subtract(readings.back().origin, eye)) > SpotApart) {
                    readings.emplace_back();
                }
                readings.back() = {eye, action == 1 ? view : Direction(angles[0], angles[1])};
                editing = true; // the circle follows the aim, not the mark's position
            }
            found = Own(found, game_angles, eye);
            Mark& mark = *found.mark;
            mark.azimuth = angles[0];
            mark.elevation = angles[1];
            if (action == 4) {
                // The menu's angles are a fixed direction: the position and the spots no
                // longer apply.
                if (mark.positioned && mark.radius >= 0.0f) {
                    mark.size = AngularSize(mark.radius, Length(Subtract(mark.position, eye)));
                }
                mark.positioned = false;
                mark.readings.clear();
                std::printf("RT sun: %s marked: azimuth %.1f, elevation %.1f (the game's "
                            "azimuth %.1f, elevation %.1f)\n",
                            name.c_str(), mark.azimuth, mark.elevation, game_angles[0],
                            game_angles[1]);
                store.Save();
                found = Find(game_angles); // the store's records moved
                readings.clear();
                editing = false;
            }
        }
    }
    Sun result = Unmarked(game);
    std::array<float, 2> sun_angles = game_angles;
    float distance = 0.0f;
    if (found) {
        const Mark& mark = *found.mark;
        result.direction = Direction(mark.azimuth, mark.elevation);
        if (const float size = DiscSize(mark, eye); size >= 0.0f) {
            result.size = size;
        }
        if (mark.brightness >= 0.0f) {
            result.brightness = mark.brightness;
        }
        sun_angles = {mark.azimuth, mark.elevation};
        if (mark.positioned) {
            const auto to = Subtract(mark.position, eye);
            distance = Length(to);
            if (!editing && distance > 1.0f) {
                result.direction = {to[0] / distance, to[1] / distance, to[2] / distance};
                sun_angles = Angles(result.direction);
            }
        }
    }
    LogDrift(game_angles, sun_angles, found);
    size_t count = 0;
    for (const auto& a : store.Areas()) {
        count += a.suns.size();
    }
    settings.rt_sun_map = int(area);
    settings.rt_sun_game_az = game_angles[0];
    settings.rt_sun_game_el = game_angles[1];
    settings.rt_sun_view_az = view_angles[0];
    settings.rt_sun_view_el = view_angles[1];
    settings.rt_sun_marked = bool(found);
    settings.rt_sun_mark_here = found && found.area->map == area;
    settings.rt_sun_az = sun_angles[0];
    settings.rt_sun_el = sun_angles[1];
    settings.rt_sun_size = result.size;
    settings.rt_sun_brightness = result.brightness;
    settings.rt_sun_count = int(count);
    settings.rt_sun_positioned = found && found.mark->positioned;
    settings.rt_sun_distance = distance;
    settings.rt_sun_readings = found ? int(Spots(*found.mark).size()) : int(readings.size());
    return result;
}

std::vector<RtSunMarks::Reading> RtSunMarks::Spots(const Mark& mark) const {
    auto spots = mark.readings;
    for (const auto& r : readings) {
        const auto near = std::ranges::find_if(spots, [&](const Reading& stored) {
            return Length(Subtract(stored.origin, r.origin)) <= SpotApart;
        });
        if (near != spots.end()) {
            *near = r;
        } else {
            spots.push_back(r);
        }
    }
    return spots;
}

void RtSunMarks::SolveAndSave(const Found& found, const std::array<float, 2>& game,
                              const std::array<float, 3>& eye) {
    Mark& mark = *found.mark;
    const std::string name = RtAreaSettings::Name(found.area->map, found.area->time);
    // Save changes nothing on screen: the disc stays on the aim, at the size seen from here.
    const float seen = DiscSize(mark, eye);
    // The session's spots join the mark's and stay with it: the spots add up across saves.
    mark.readings = Spots(mark);
    const size_t spots = mark.readings.size();
    if (!readings.empty()) {
        const Reading aim = readings.back();
        std::array<float, 3> point;
        float distance, miss;
        if (Place(mark.readings, aim, point, distance, miss)) {
            mark.positioned = true;
            mark.position = point;
            const auto angles = Angles(aim.direction);
            mark.azimuth = angles[0];
            mark.elevation = angles[1];
            if (seen >= 0.0f) {
                mark.radius = std::tan(seen * Pi / 360.0f) * Length(Subtract(point, eye));
                mark.size = -1.0f;
            }
            std::printf("RT sun: %s marked at a world point (%.1f %.1f %.1f), %.0f m along this "
                        "spot's aim: %zu spots, the other aims pass it %.2f degrees off on "
                        "average (the game's azimuth %.1f, elevation %.1f)\n",
                        name.c_str(), point[0], point[1], point[2], distance, spots, miss,
                        game[0], game[1]);
            std::string each;
            for (const auto& r : mark.readings) {
                char text[16];
                std::snprintf(text, sizeof(text), " %.2f", Miss(r.origin, r.direction, point));
                each += text;
            }
            std::printf("RT sun: each spot's aim off the point, degrees:%s\n", each.c_str());
            store.Save();
            return;
        }
        if (spots == 1) {
            std::printf("RT sun: one spot so far: a fixed direction saved; mark the disc again "
                        "from another spot (more than %.0f m away, the farther the better) and "
                        "Save mark: the spots add up across saves and pin the sun's place in the "
                        "world\n",
                        SpotApart);
        } else {
            std::printf("RT sun: %zu spots' aims do not single out a point (spots too close "
                        "together or aims scattered): a fixed direction saved; another spot "
                        "farther away may settle it\n",
                        spots);
        }
        mark.positioned = false;
        mark.size = seen;
        mark.radius = -1.0f;
    }
    if (mark.positioned) {
        std::printf("RT sun: %s marked at a world point (%.1f %.1f %.1f) (the game's "
                    "azimuth %.1f, elevation %.1f)\n",
                    name.c_str(), mark.position[0], mark.position[1], mark.position[2], game[0],
                    game[1]);
    } else {
        std::printf("RT sun: %s marked: azimuth %.1f, elevation %.1f, disc %.2f, %zu spot%s "
                    "kept (the game's azimuth %.1f, elevation %.1f)\n",
                    name.c_str(), mark.azimuth, mark.elevation, mark.size, spots,
                    spots == 1 ? "" : "s", game[0], game[1]);
    }
    store.Save();
}

bool RtSunMarks::Place(const std::vector<Reading>& spots, const Reading& aim,
                       std::array<float, 3>& point, float& distance, float& mean_miss) {
    float baseline = 0.0f;
    for (const auto& a : spots) {
        for (const auto& b : spots) {
            baseline = std::max(baseline, Length(Subtract(a.origin, b.origin)));
        }
    }
    if (spots.size() < 2 || baseline < MinBaseline) {
        return false;
    }
    // Least squares along the aim's ray: where the other rays pass nearest. The aim's own
    // spot adds nothing to either sum.
    double along = 0.0, across = 0.0;
    for (const auto& r : spots) {
        const auto from = Subtract(aim.origin, r.origin);
        const double c = Dot(aim.direction, r.direction);
        along += Dot(aim.direction, from) - c * Dot(r.direction, from);
        across += 1.0 - c * c;
    }
    if (across < 1e-6) {
        return false; // the rays are parallel
    }
    distance = float(-along / across);
    if (distance < 1.0f) {
        return false; // behind the camera
    }
    for (int i = 0; i < 3; ++i) {
        point[i] = aim.origin[i] + distance * aim.direction[i];
    }
    mean_miss = 0.0f;
    for (const auto& r : spots) {
        if (Dot(Subtract(point, r.origin), r.direction) < 1.0f) {
            return false; // behind or at a camera
        }
        mean_miss += Miss(r.origin, r.direction, point);
    }
    mean_miss /= float(spots.size() - 1); // the aim's own spot misses by nothing
    return mean_miss < MaxMiss;
}

void RtSunMarks::LogDrift(const std::array<float, 2>& game, const std::array<float, 2>& sun,
                          const Found& found) {
    const bool marked = bool(found);
    if (log_lines >= MaxLogLines ||
        (marked == logged_marked && area == logged_area && time == logged_time &&
         std::abs(AngleDifference(game[0], logged_game[0])) < LogStep &&
         std::abs(game[1] - logged_game[1]) < LogStep &&
         std::abs(AngleDifference(sun[0], logged_sun[0])) < LogStep &&
         std::abs(sun[1] - logged_sun[1]) < LogStep)) {
        return;
    }
    logged_game = game;
    logged_sun = sun;
    logged_area = area;
    logged_time = time;
    logged_marked = marked;
    const std::string name = RtAreaSettings::Name(area, time);
    if (marked) {
        std::printf("RT sun: %s, the game's vector az %.2f el %.2f -> %s's mark (game %.2f "
                    "%.2f%s): sun az %.2f el %.2f\n",
                    name.c_str(), game[0], game[1],
                    RtAreaSettings::Name(found.area->map, found.area->time).c_str(),
                    found.mark->game_azimuth, found.mark->game_elevation,
                    found.mark->positioned ? ", a world point" : "", sun[0], sun[1]);
    } else {
        std::printf("RT sun: %s, the game's vector az %.2f el %.2f -> no mark, the game's "
                    "vector lights\n",
                    name.c_str(), game[0], game[1]);
    }
    if (++log_lines == MaxLogLines) {
        std::printf("RT sun: drift log full (%d lines), quiet from here\n", MaxLogLines);
    }
}

} // namespace Vulkan
