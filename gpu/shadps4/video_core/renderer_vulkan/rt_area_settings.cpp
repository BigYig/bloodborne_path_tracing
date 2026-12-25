// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_area_settings.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace Vulkan {

namespace {

namespace FogLook = BbSettings::FogLook;

constexpr const char* FileName = "rt_areas.txt";

/// a - b in degrees, wrapped to [-180, 180).
float AngleDifference(float a, float b) {
    return std::remainder(a - b, 360.0f);
}

std::string_view Trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

/// Reads up to `count` blank-separated numbers from the text. Returns how many were read.
int Numbers(std::string_view text, float* out, int count) {
    int read = 0;
    const std::string copy(text);
    const char* p = copy.c_str();
    while (read < count) {
        char* end = nullptr;
        const float value = std::strtof(p, &end);
        if (end == p) {
            break;
        }
        out[read++] = value;
        p = end;
    }
    return read;
}

/// Formats a number for the file: up to four decimals, no trailing zeros (0.015, 107, 2.5).
std::string Number(float value) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.4f", value);
    std::string s(text);
    if (s.find('.') != std::string::npos) {
        while (s.back() == '0') {
            s.pop_back();
        }
        if (s.back() == '.') {
            s.pop_back();
        }
    }
    return s == "-0" ? "0" : s;
}

std::string Joined(const float* values, int count) {
    std::string s;
    for (int i = 0; i < count; ++i) {
        s += (i ? " " : "") + Number(values[i]);
    }
    return s;
}

/// The field index of a fog key (its first component), or -1 if the key is unknown.
int FogKeyIndex(std::string_view key) {
    for (int k = 0; k < FogLook::Count; ++k) {
        if (FogLook::Fields[k].key && key == FogLook::Fields[k].key) {
            return k;
        }
    }
    return -1;
}

void WriteKey(FILE* file, const char* key, const std::string& value) {
    std::fprintf(file, "%s = %s\n", key, value.c_str());
}

/// Parses a light line's value: "<x> <y> <z> [intensity <x>] [reach <m>] [colour <r> <g> <b>]
/// [offset <x> <y> <z>] [panel <w> <h>] [facing <x> <y> <z>] [turn <degrees>]
/// [beam <spread> [tilt <degrees>]] [at <the mesh's placement key>]".
bool ParseLight(std::string_view value, RtAreaSettings::Light& light) {
    std::vector<std::string> words;
    for (size_t at = 0; at < value.size();) {
        while (at < value.size() && std::isspace(static_cast<unsigned char>(value[at]))) {
            ++at;
        }
        size_t end = at;
        while (end < value.size() && !std::isspace(static_cast<unsigned char>(value[end]))) {
            ++end;
        }
        if (end > at) {
            words.emplace_back(value.substr(at, end - at));
        }
        at = end;
    }
    size_t next = 0;
    const auto numbers = [&](float* out, int count) {
        for (int i = 0; i < count; ++i, ++next) {
            if (next >= words.size()) {
                return false;
            }
            char* end = nullptr;
            out[i] = std::strtof(words[next].c_str(), &end);
            if (end == words[next].c_str() || *end != 0) {
                return false;
            }
        }
        return true;
    };
    if (!numbers(light.position.data(), 3)) {
        return false;
    }
    while (next < words.size()) {
        const std::string& word = words[next++];
        if (word == "intensity") {
            if (!numbers(&light.intensity, 1)) {
                return false;
            }
        } else if (word == "reach") {
            if (!numbers(&light.reach, 1)) {
                return false;
            }
        } else if (word == "colour") {
            if (!numbers(light.colour.data(), 3)) {
                return false;
            }
        } else if (word == "offset") {
            if (!numbers(light.offset.data(), 3)) {
                return false;
            }
        } else if (word == "panel") {
            // An area light: its width and height (m).
            float size[2];
            if (!numbers(size, 2) || !(size[0] > 0.0f) || !(size[1] > 0.0f)) {
                return false;
            }
            light.panel = true;
            light.width = size[0];
            light.height = size[1];
        } else if (word == "facing") {
            if (!numbers(light.facing.data(), 3)) {
                return false;
            }
        } else if (word == "turn") {
            if (!numbers(&light.turn, 1)) {
                return false;
            }
        } else if (word == "beam") {
            if (!numbers(&light.spread, 1) || !(light.spread >= 0.0f)) {
                return false;
            }
            light.beam = true;
            if (next < words.size() && words[next] == "tilt") {
                ++next;
                if (!numbers(&light.beam_tilt, 1) || !std::isfinite(light.beam_tilt)) {
                    return false;
                }
                light.beam_tilt = std::clamp(light.beam_tilt, -RtAreaSettings::BeamTiltMax,
                                            RtAreaSettings::BeamTiltMax);
            }
        } else if (word == "at") {
            // The rest of the line is the mesh's placement key, as RtMeshMarks writes it.
            light.mesh = "at";
            for (; next < words.size(); ++next) {
                light.mesh += " " + words[next];
            }
        } else {
            return false;
        }
    }
    light.beam = light.beam && light.panel;
    if (!light.beam) {
        light.beam_tilt = 0.0f;
    }
    return light.intensity > 0.0f && light.reach > 0.0f;
}

std::string LightLine(const RtAreaSettings::Light& light) {
    std::string s = Joined(light.position.data(), 3) + "  intensity " + Number(light.intensity) +
                    "  reach " + Number(light.reach) + "  colour " +
                    Joined(light.colour.data(), 3);
    if (light.offset != std::array<float, 3>{}) {
        s += "  offset " + Joined(light.offset.data(), 3);
    }
    if (light.panel) {
        s += "  panel " + Number(light.width) + " " + Number(light.height) + "  facing " +
             Joined(light.facing.data(), 3);
        if (light.turn != 0.0f) {
            s += "  turn " + Number(light.turn);
        }
        if (light.beam) {
            s += "  beam " + Number(light.spread);
            if (light.beam_tilt != 0.0f) {
                s += "  tilt " + Number(light.beam_tilt);
            }
        }
    }
    if (!light.distant && !light.mesh.empty()) {
        s += "  " + light.mesh;
    }
    return s;
}

} // namespace

std::filesystem::path RtAreaSettings::SettingsDirectory() {
    const char* config = std::getenv("BB_CONFIG");
    return config && config[0] ? std::filesystem::path(config).parent_path()
                               : std::filesystem::path{};
}

bool RtAreaSettings::SameVector(float azimuth_a, float elevation_a, float azimuth_b,
                                float elevation_b) noexcept {
    return std::abs(AngleDifference(azimuth_a, azimuth_b)) <= SameGame &&
           std::abs(elevation_a - elevation_b) <= SameGame;
}

RtAreaSettings::RtAreaSettings() {
    Load();
}

RtAreaSettings::Area* RtAreaSettings::Find(u32 map, int time) noexcept {
    const auto found = std::ranges::find_if(
        areas, [&](const Area& a) { return a.map == map && a.time == time; });
    return found == areas.end() ? nullptr : &*found;
}

RtAreaSettings::Area& RtAreaSettings::Ensure(u32 map, int time) {
    if (Area* found = Find(map, time)) {
        return *found;
    }
    areas.push_back({.map = map, .time = time});
    return areas.back();
}

std::string RtAreaSettings::Name(u32 map, int time) {
    std::string name = "area " + std::to_string(map);
    if (time != AnyTime) {
        name += ", time of day " + std::to_string(time);
    }
    return name;
}

void RtAreaSettings::Reload() {
    // The lights keep their ids, since the menu's selection holds one. A light read again
    // takes the id of the old light at the same place, with the same mesh, in the same area.
    struct Old {
        u32 map;
        Light light;
        bool taken = false;
    };
    std::vector<Old> old;
    for (const auto& area : areas) {
        for (const auto& light : area.lights) {
            old.push_back({area.map, light});
        }
    }
    areas.clear();
    Load();
    for (auto& area : areas) {
        for (auto& light : area.lights) {
            for (auto& o : old) {
                bool same = !o.taken && o.map == area.map && o.light.distant == light.distant &&
                            o.light.mesh == light.mesh;
                for (size_t k = 0; same && k < 3; ++k) {
                    same = std::abs(o.light.position[k] - light.position[k]) < 2e-3f;
                }
                if (same) {
                    light.id = o.light.id;
                    o.taken = true;
                    break;
                }
            }
        }
    }
}

void RtAreaSettings::Load() {
    const auto path = SettingsDirectory() / FileName;
    FILE* file = std::fopen(path.string().c_str(), "r");
    if (!file) {
        // No file yet: import the older per-kind files, if any, and leave them as they are.
        ImportSunMarks(SettingsDirectory() / "rt_sun_marks.txt");
        ImportSkyMarks(SettingsDirectory() / "rt_sky_marks.txt");
        if (!areas.empty()) {
            std::printf("RT areas: %zu area%s imported from the older mark files into %s\n",
                        areas.size(), areas.size() == 1 ? "" : "s", path.string().c_str());
            Save();
        }
        return;
    }
    // Sections: [area N], [area N / sun AZ EL], [area N / sky AZ EL], [area N / lights], with
    // "area N time T" in place of "area N" for one time of day. Key = value lines follow each.
    enum class Section { None, Area, Sun, Sky, Lights } section = Section::None;
    Area* area = nullptr;
    SunMark* sun = nullptr;
    SkyMark* sky = nullptr;
    int line_number = 0, problems = 0;
    char buffer[512];
    while (std::fgets(buffer, sizeof(buffer), file)) {
        ++line_number;
        std::string_view line(buffer);
        if (const auto hash = line.find('#'); hash != std::string_view::npos) {
            line = line.substr(0, hash);
        }
        line = Trim(line);
        if (line.empty()) {
            continue;
        }
        const auto problem = [&](const char* what) {
            if (++problems <= 20) {
                std::printf("RT areas: %s line %d: %s: %.*s\n", FileName, line_number, what,
                            int(line.size()), line.data());
            }
        };
        if (line.front() == '[') {
            section = Section::None;
            sun = nullptr;
            sky = nullptr;
            unsigned map = 0;
            int time = AnyTime;
            char kind[8] = {};
            float game[2] = {};
            const std::string header(line);
            int read = 0, used = 0;
            if (std::sscanf(header.c_str(), "[ area %u%n", &map, &used) == 1) {
                int value = 0, more = 0;
                if (std::sscanf(header.c_str() + used, " time %d%n", &value, &more) == 1 &&
                    value >= 0) {
                    time = value;
                    used += more;
                }
                const int rest = std::sscanf(header.c_str() + used, " / %7s %f %f", kind,
                                             &game[0], &game[1]);
                read = 1 + std::max(rest, 0);
            }
            // Area 0 holds marks made before the area was known (a sun there serves any area).
            // Only a header without a '/' is the area's own section: sscanf reads the map of
            // a sun or sky header just as well.
            const bool plain = header.find('/') == std::string::npos;
            if (read >= 1 && plain) {
                area = &Ensure(map, time);
                section = Section::Area;
            } else if (read == 4 && std::strcmp(kind, "sun") == 0) {
                area = &Ensure(map, time);
                area->suns.push_back({.game_azimuth = game[0], .game_elevation = game[1]});
                sun = &area->suns.back();
                section = Section::Sun;
            } else if (read == 4 && std::strcmp(kind, "sky") == 0) {
                area = &Ensure(map, time);
                area->skies.push_back({.game_azimuth = game[0], .game_elevation = game[1]});
                sky = &area->skies.back();
                section = Section::Sky;
            } else if (read >= 2 && std::strncmp(kind, "lights", 6) == 0) {
                if (time != AnyTime) {
                    problem("lights are kept per area, not per time of day: taken for the area");
                }
                area = &Ensure(map);
                section = Section::Lights;
            } else {
                problem("not a section this file knows");
            }
            continue;
        }
        const auto equals = line.find('=');
        if (equals == std::string_view::npos || section == Section::None) {
            problem(section == Section::None ? "a value outside any section" : "not key = value");
            continue;
        }
        const std::string_view key = Trim(line.substr(0, equals));
        const std::string_view value = Trim(line.substr(equals + 1));
        if (section == Section::Lights) {
            // One light per line: "light" is kept with a mesh, "distant" is a long distance light.
            Light light;
            light.distant = key == "distant";
            if (key != "light" && !light.distant) {
                problem("not a key this section knows");
            } else if (!ParseLight(value, light) || (!light.distant && light.mesh.empty())) {
                problem(light.distant ? "not a light" : "not a light kept with a mesh");
            } else {
                light.id = next_light_id++;
                area->lights.push_back(std::move(light));
            }
            continue;
        }
        float numbers[6] = {};
        const int count = Numbers(value, numbers, 6);
        bool known = true;
        switch (section) {
        case Section::Area: {
            if (key == "sun_size" && count >= 1) {
                area->sun_defaults.size = std::max(numbers[0], 0.0f);
                break;
            }
            if (key == "sun_brightness" && count >= 1) {
                area->sun_defaults.brightness = std::max(numbers[0], 0.0f);
                break;
            }
            // Ignore older area overrides for fog behavior that now uses global tuning.
            if (key == "rt_fog_self_shadow" || key == "rt_fog_source" ||
                key == "rt_fog_hide_sprites" || key == "rt_fog_shape" ||
                key == "rt_fog_near_amount" || key == "rt_fog_near_reach" ||
                key == "rt_fog_level_hide" || key == "rt_fog_level_count") {
                break;
            }
            const int k = FogKeyIndex(key);
            if (k < 0) {
                known = false;
                break;
            }
            const auto& field = FogLook::Fields[k];
            if (count < field.components) {
                problem("too few numbers");
                break;
            }
            for (int c = 0; c < field.components; ++c) {
                const auto& component = FogLook::Fields[k + c];
                area->fog.values[size_t(k + c)] =
                    std::clamp(numbers[c], component.min, component.max);
                area->fog.own |= FogLook::Bit(k + c);
            }
            break;
        }
        case Section::Sun:
            if (key == "direction" && count >= 2) {
                sun->azimuth = numbers[0];
                sun->elevation = std::clamp(numbers[1], -90.0f, 90.0f);
            } else if (key == "size" && count >= 1) {
                sun->size = numbers[0] >= 0.0f ? numbers[0] : -1.0f;
            } else if (key == "brightness" && count >= 1) {
                sun->brightness = std::max(numbers[0], 0.0f);
            } else if (key == "position" && count >= 3) {
                sun->positioned = true;
                sun->position = {numbers[0], numbers[1], numbers[2]};
            } else if (key == "radius" && count >= 1) {
                sun->radius = numbers[0] >= 0.0f ? numbers[0] : -1.0f;
            } else if (key == "reading" && count >= 6) {
                sun->readings.push_back({{numbers[0], numbers[1], numbers[2]},
                                         {numbers[3], numbers[4], numbers[5]}});
            } else {
                known = false;
            }
            break;
        case Section::Sky:
            if (key == "brightness" && count >= 1) {
                sky->sky.brightness = numbers[0];
            } else if (key == "horizon" && count >= 1) {
                sky->sky.horizon = numbers[0];
            } else if (key == "overhead" && count >= 1) {
                sky->sky.overhead = numbers[0];
            } else if (key == "colour" && count >= 3) {
                sky->sky.colour = {numbers[0], numbers[1], numbers[2]};
                sky->sky.colour_set = true;
            } else {
                known = false;
            }
            break;
        default:
            break;
        }
        if (!known) {
            problem("not a key this section knows");
        }
    }
    std::fclose(file);
    std::erase_if(areas, [](const Area& a) { return a.Empty(); });
    size_t suns = 0, skies = 0, fogs = 0, lights = 0, distant = 0;
    for (const auto& a : areas) {
        suns += a.suns.size();
        skies += a.skies.size();
        fogs += a.fog.own != 0;
        lights += a.lights.size();
        distant += size_t(std::ranges::count_if(a.lights, &Light::distant));
    }
    ++lights_version;
    std::printf("RT areas: %zu record%s (areas and their times of day) from %s: %zu sun, %zu "
                "sky, %zu fog settings, %zu placed lights (%zu of them long distance)%s\n",
                areas.size(), areas.size() == 1 ? "" : "s", path.string().c_str(), suns, skies,
                fogs, lights, distant, problems ? " (lines skipped, see above)" : "");
}

void RtAreaSettings::ImportSunMarks(const std::filesystem::path& path) {
    FILE* file = std::fopen(path.string().c_str(), "r");
    if (!file) {
        return;
    }
    int imported = 0;
    char line[256];
    while (std::fgets(line, sizeof(line), file)) {
        unsigned map = 0;
        SunMark mark{};
        if (line[0] == '#' ||
            std::sscanf(line, "%u game %f %f sun %f %f", &map, &mark.game_azimuth,
                        &mark.game_elevation, &mark.azimuth, &mark.elevation) < 5) {
            continue;
        }
        if (const char* size = std::strstr(line, " size ")) {
            if (std::sscanf(size, " size %f", &mark.size) != 1 || mark.size < 0.0f) {
                mark.size = -1.0f;
            }
        }
        if (const char* at = std::strstr(line, " at ")) {
            float x, y, z, r = -1.0f;
            if (std::sscanf(at, " at %f %f %f r %f", &x, &y, &z, &r) >= 3) {
                mark.positioned = true;
                mark.position = {x, y, z};
                mark.radius = r;
            }
        }
        Ensure(map).suns.push_back(mark);
        ++imported;
    }
    std::fclose(file);
    std::printf("RT areas: %d sun mark%s imported from %s\n", imported, imported == 1 ? "" : "s",
                path.string().c_str());
}

void RtAreaSettings::ImportSkyMarks(const std::filesystem::path& path) {
    FILE* file = std::fopen(path.string().c_str(), "r");
    if (!file) {
        return;
    }
    // The old mark's 'fog' value scaled the fog densities; it becomes the area's own densities.
    const auto defaults = BbSettings::DefaultFogLook();
    int imported = 0;
    char line[256];
    while (std::fgets(line, sizeof(line), file)) {
        unsigned map = 0;
        SkyMark mark{};
        float fog = 1.0f;
        if (line[0] == '#' ||
            std::sscanf(line, "%u game %f %f brightness %f horizon %f overhead %f", &map,
                        &mark.game_azimuth, &mark.game_elevation, &mark.sky.brightness,
                        &mark.sky.horizon, &mark.sky.overhead) < 6) {
            continue;
        }
        if (const char* colour = std::strstr(line, " colour ")) {
            auto& c = mark.sky.colour;
            mark.sky.colour_set = std::sscanf(colour, " colour %f %f %f", &c[0], &c[1], &c[2]) == 3;
        }
        if (const char* amount = std::strstr(line, " fog ")) {
            if (std::sscanf(amount, " fog %f", &fog) != 1) {
                fog = 1.0f;
            }
        }
        Area& area = Ensure(map);
        area.skies.push_back(mark);
        if (fog != 1.0f) {
            for (const auto key : {FogLook::Density, FogLook::PuffDensity}) {
                area.fog.values[key] = defaults[key] * fog;
                area.fog.own |= FogLook::Bit(key);
            }
            std::printf("RT areas: area %u's fog amount %.2f became its own densities (%s, %s)\n",
                        map, fog, Number(area.fog.values[FogLook::Density]).c_str(),
                        Number(area.fog.values[FogLook::PuffDensity]).c_str());
        }
        ++imported;
    }
    std::fclose(file);
    std::printf("RT areas: %d sky mark%s imported from %s\n", imported, imported == 1 ? "" : "s",
                path.string().c_str());
}

bool RtAreaSettings::Save() {
    std::erase_if(areas, [](const Area& a) { return a.Empty(); });
    std::ranges::sort(areas, [](const Area& a, const Area& b) {
        return a.map != b.map ? a.map < b.map : a.time < b.time;
    });
    const auto path = SettingsDirectory() / FileName;
    FILE* file = std::fopen(path.string().c_str(), "w");
    if (!file) {
        std::printf("RT areas: cannot write %s\n", path.string().c_str());
        return false;
    }
    std::fprintf(
        file,
        "# bbport: settings per game area (in-game menu: Path tracing; docs/RT_SHADOWS.md,\n"
        "# \"Per-area settings\").\n"
        "#\n"
        "# One [area N] section per area, N the game's map as AA*100 + BB (2401 = m24_01).\n"
        "# [area 0] holds the defaults: the fog's (the menu's Make this area's fog the\n"
        "# defaults) and the sun's (Make this sun the defaults), and marks made before the\n"
        "# area was known (a sun there serves any area). An area lists only what differs\n"
        "# from the defaults: whatever it leaves out takes them.\n"
        "# The game rewrites this file when a menu slider is let go; edit it by hand with the\n"
        "# game closed. Lines from a # on are comments.\n"
        "#\n"
        "# [area N]                             the volumetric fog's look here, under the keys\n"
        "#   rt_fog_density = 0.015             bbport.ini uses (area 0's values are the\n"
        "#                                      defaults, the ini's for keys it lacks):\n"
        "#   rt_fog_colour = <r> <g> <b>        density, puff density, height, wind, forward,\n"
        "#   ...                                ambient, sun, lamps, colour,\n"
        "#                                      smoke_amount, window_beam,\n"
        "#                                      shape_fill, mist_height, game,\n"
        "#                                      distance; the far haze:\n"
        "#                                      far_density, far_start, far_height,\n"
        "#                                      far_max, far_sky, far_sun, far_lights,\n"
        "#                                      far_colour, far_floor_on, far_floor,\n"
        "#                                      far_over_sky; the game's wind: wind_follow;\n"
        "#                                      wisps: detail,\n"
        "#                                      mist_detail, mist_detail_size,\n"
        "#                                      wisp_style, worley, stringy;\n"
        "#                                      mist at the mist hint sprites' level:\n"
        "#                                      level_density, level_reach,\n"
        "#                                      level_height, level_offset,\n"
        "#                                      level_wind, level_dense;\n"
        "#                                      the glow's share: forward_share;\n"
        "#                                      the window beams' dust: beam_dust\n"
        "#\n"
        "# [area N time T]                      the area at one time of day, T the number of\n"
        "#   rt_fog_density = 0.004             the light set the game opened for the map\n"
        "#   ...                                (Central Yharnam: 0 in the evening, 2 at\n"
        "#                                      night; each map's own numbers). The menu\n"
        "#                                      saves here. It lists what differs from\n"
        "#                                      [area N], which serves every time of day\n"
        "#                                      there. The sun and sky sections take the\n"
        "#                                      same \"time T\"; the lights do not.\n"
        "#\n"
        "# [area 0]                             the sun's defaults: the disc across and the\n"
        "#   sun_size = <degrees>               light x this, for a sun mark that gives neither\n"
        "#   sun_brightness = <x>               and a time of day without a mark (0.5 and 1\n"
        "#                                      without these).\n"
        "#\n"
        "# [area N / sun AZ EL]                 path tracing's sun while the game lights the\n"
        "#   direction = <azimuth> <elevation>  area from AZ EL (its own light vector: the\n"
        "#   size = <degrees>                   area's lighting and time of day; degrees,\n"
        "#   brightness = <x>                   azimuth around +y from +x toward +z). Without\n"
        "#   position = <x> <y> <z>             one, the game's vector lights. size: the disc\n"
        "#   radius = <metres>                  across (without it, area 0's sun_size).\n"
        "#   reading = <x> <y> <z> <dx> <dy> <dz>  brightness: the sun's light x this\n"
        "#                                      (without it, area 0's sun_brightness).\n"
        "#                                      position: where the game draws the disc in the\n"
        "#                                      world (the sky has parallax) - the lit sun then\n"
        "#                                      follows the camera toward it and direction is\n"
        "#                                      the last save's; radius: the disc's size there.\n"
        "#                                      reading: a marking spot (the camera and its aim\n"
        "#                                      at the disc), one line per spot; two or more far\n"
        "#                                      apart place the disc, and they add up over saves.\n"
        "#\n"
        "# [area N / sky AZ EL]                 the light from the sky for that vector. Without\n"
        "#   brightness = <x>                   one, the game's sky. brightness: x Sky light.\n"
        "#   horizon = <x>                      horizon, overhead: the sky's light from the\n"
        "#   overhead = <x>                     horizon up to straight overhead x these (1: the\n"
        "#   colour = <r> <g> <b>               game's sky). colour: the sky light's colour\n"
        "#                                      (0-1, brightest channel 1 for the game's level);\n"
        "#                                      without it, the colour of the sky the game draws.\n"
        "#\n"
        "# [area N / lights]                    the lights placed in the area (the menu's Placed\n"
        "#   light = <x> <y> <z> intensity <x> reach <m> colour <r> <g> <b>\n"
        "#           [offset <x> <y> <z>] at <its mesh>\n"
        "#   distant = <x> <y> <z> intensity <x> reach <m> colour <r> <g> <b>\n"
        "#           [offset <x> <y> <z>]\n"
        "#                                      lights), one per line (shown on two here). light:\n"
        "#                                      kept with the mesh it was placed on (its shaders,\n"
        "#                                      triangles and box) - it comes and goes with that\n"
        "#                                      mesh. distant: a long distance light, a key light\n"
        "#                                      for far geometry - always there in its area, and\n"
        "#                                      first to a place among the lamps traced. x y z:\n"
        "#                                      the placed point (world, metres); the light "
        "shines\n"
        "#                                      from there plus offset and fades to nothing at\n"
        "#                                      reach. [area 0 / lights]: in every area.\n"
        "#   ... panel <width> <height> facing <x> <y> <z> [turn <degrees>]  (either kind,\n"
        "#                                      before \"at\") an area light: a lit rectangle\n"
        "#                                      (metres) centred where the light shines,\n"
        "#                                      lighting only the side its facing vector\n"
        "#                                      (world) points to; turn: about that vector\n"
        "#                                      (0: the width runs level).\n"
        "#   ... panel ... beam <spread>        the rectangle shines as a window light does,\n"
        "#       [tilt <degrees>]               within spread degrees and up to reach. Positive\n"
        "#                                      tilt aims the beam down from the panel's\n"
        "#                                      facing without moving the rectangle.\n");
    for (const auto& area : areas) {
        // The section's name: "area 2401" or "area 2401 time 0".
        std::string name = "area " + std::to_string(area.map);
        if (area.time != AnyTime) {
            name += " time " + std::to_string(area.time);
        }
        if (area.map == 0) {
            std::fprintf(file, "\n[area 0]  # the fog's and the sun's defaults; marks made "
                               "before the area was known\n");
        } else if (area.time != AnyTime) {
            std::fprintf(file, "\n[%s]  # m%02u_%02u, the game's light set %d\n", name.c_str(),
                         area.map / 100, area.map % 100, area.time);
        } else {
            std::fprintf(file, "\n[%s]  # m%02u_%02u\n", name.c_str(), area.map / 100,
                         area.map % 100);
        }
        for (int k = 0; k < FogLook::Count; ++k) {
            const auto& field = FogLook::Fields[k];
            if (!field.key || !(area.fog.own & FogLook::Bit(k))) {
                continue;
            }
            WriteKey(file, field.key, Joined(&area.fog.values[size_t(k)], field.components));
        }
        if (area.sun_defaults.size >= 0.0f) {
            WriteKey(file, "sun_size", Number(area.sun_defaults.size));
        }
        if (area.sun_defaults.brightness >= 0.0f) {
            WriteKey(file, "sun_brightness", Number(area.sun_defaults.brightness));
        }
        auto suns = area.suns;
        std::ranges::sort(suns, [](const SunMark& a, const SunMark& b) {
            return a.game_azimuth < b.game_azimuth;
        });
        for (const auto& m : suns) {
            std::fprintf(file, "\n[%s / sun %s %s]\n", name.c_str(),
                         Number(m.game_azimuth).c_str(), Number(m.game_elevation).c_str());
            const float direction[2] = {m.azimuth, m.elevation};
            WriteKey(file, "direction", Joined(direction, 2));
            if (m.size >= 0.0f) {
                WriteKey(file, "size", Number(m.size));
            }
            if (m.brightness >= 0.0f) {
                WriteKey(file, "brightness", Number(m.brightness));
            }
            if (m.positioned) {
                WriteKey(file, "position", Joined(m.position.data(), 3));
                if (m.radius >= 0.0f) {
                    WriteKey(file, "radius", Number(m.radius));
                }
            }
            for (const auto& r : m.readings) {
                const float spot[6] = {r.origin[0],    r.origin[1],    r.origin[2],
                                       r.direction[0], r.direction[1], r.direction[2]};
                WriteKey(file, "reading", Joined(spot, 6));
            }
        }
        auto skies = area.skies;
        std::ranges::sort(skies, [](const SkyMark& a, const SkyMark& b) {
            return a.game_azimuth < b.game_azimuth;
        });
        for (const auto& m : skies) {
            std::fprintf(file, "\n[%s / sky %s %s]\n", name.c_str(),
                         Number(m.game_azimuth).c_str(), Number(m.game_elevation).c_str());
            WriteKey(file, "brightness", Number(m.sky.brightness));
            WriteKey(file, "horizon", Number(m.sky.horizon));
            WriteKey(file, "overhead", Number(m.sky.overhead));
            if (m.sky.colour_set) {
                WriteKey(file, "colour", Joined(m.sky.colour.data(), 3));
            }
        }
        if (!area.lights.empty()) {
            // Long distance lights first, then the others grouped by mesh.
            std::vector<const Light*> lights;
            for (const auto& light : area.lights) {
                lights.push_back(&light);
            }
            std::ranges::stable_sort(lights, [](const Light* a, const Light* b) {
                if (a->distant != b->distant) {
                    return a->distant;
                }
                return a->mesh != b->mesh ? a->mesh < b->mesh : a->position < b->position;
            });
            std::fprintf(file, "\n[area %u / lights]%s\n", area.map,
                         area.map == 0 ? "  # in every area" : "");
            for (const Light* light : lights) {
                WriteKey(file, light->distant ? "distant" : "light", LightLine(*light));
            }
        }
    }
    return std::fclose(file) == 0;
}

} // namespace Vulkan
