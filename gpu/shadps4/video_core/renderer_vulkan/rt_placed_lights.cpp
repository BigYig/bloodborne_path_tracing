// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_placed_lights.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/rt_movable_objects.h"

namespace Vulkan {

void RtPlacedLights::Pump() {
    std::vector<std::string> wanted;
    char maps[8][16];
    const u32 map_count = runtime_loaded_maps(maps, 8);
    char opened[32][24];
    const u32 opened_count = runtime_loaded_lights(opened, 32);
    for (u32 m = 0; m < map_count; ++m) {
        // The light files sit in the map's base folder: m24_01_00_01 -> m24_01_00_00.
        const std::string map(maps[m], strnlen(maps[m], sizeof(maps[m])));
        const std::string dir = map.size() >= 9 ? map.substr(0, 9) + "_00" : map;
        bool any = false;
        for (u32 i = 0; i < opened_count; ++i) {
            std::string name(opened[i], strnlen(opened[i], sizeof(opened[i])));
            if (name.starts_with(dir + "_")) {
                wanted.push_back(std::move(name));
                any = true;
            }
        }
        if (!any) {
            wanted.push_back(dir + "_*");
        }
    }
    std::ranges::sort(wanted);
    wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
    if (wanted == files) {
        return;
    }
    files = wanted;

    std::vector<Light> out;
    std::string read_names;
    for (const auto& file : wanted) {
        std::vector<std::string> names;
        if (file.ends_with("_*")) {
            for (int variant = 0; variant < 10; ++variant) {
                char suffix[8];
                std::snprintf(suffix, sizeof(suffix), "%04d", variant);
                names.push_back(file.substr(0, file.size() - 1) + suffix);
            }
        } else {
            names.push_back(file);
        }
        for (const auto& name : names) {
            std::vector<u8> btl;
            if (!RtMovableObjects::ReadGameFile("/app0/dvdroot_ps4/map/" + name.substr(0, 12) +
                                                    "/" + name + ".btl.dcx",
                                                btl)) {
                continue;
            }
            std::vector<RtMapFiles::Light> parsed;
            if (!RtMapFiles::ParseBtl(btl, parsed)) {
                std::printf("RT lamps: %s.btl.dcx did not parse\n", name.c_str());
                continue;
            }
            read_names += (read_names.empty() ? "" : ", ") + name;
            const std::array<float, 3>& offset = MapOffset(name.substr(0, 12));
            if (offset != std::array<float, 3>{}) {
                char text[64];
                std::snprintf(text, sizeof(text), " (moved by %g %g %g)", offset[0], offset[1],
                              offset[2]);
                read_names += text;
            }
            for (auto& light : parsed) {
                for (size_t c = 0; c < 3; ++c) {
                    light.position[c] += offset[c];
                }
                const bool known = std::ranges::any_of(out, [&](const Light& other) {
                    float d2 = 0.0f;
                    for (size_t c = 0; c < 3; ++c) {
                        const float d = other.light.position[c] - light.position[c];
                        d2 += d * d;
                    }
                    return d2 < 0.09f;
                });
                if (!known) {
                    out.push_back({std::move(light), name});
                }
            }
        }
    }
    lights = std::move(out);
    ++version;
    if (!wanted.empty()) {
        std::printf("RT lamps: placed lights: %zu point lights from %s\n", lights.size(),
                    read_names.empty() ? "no light files" : read_names.c_str());
    }
}

const std::array<float, 3>& RtPlacedLights::MapOffset(const std::string& map) {
    const auto [known, added] = offsets.try_emplace(map);
    if (added) {
        std::vector<u8> msb;
        if (!RtMovableObjects::ReadGameFile("/app0/dvdroot_ps4/map/mapstudio/" + map + ".msb.dcx",
                                            msb) ||
            !RtMapFiles::ParseMsbMapOffset(msb, known->second)) {
            std::printf("RT lamps: %s.msb.dcx not read: its placed lights are not moved\n",
                        map.c_str());
        }
    }
    return known->second;
}

u32 RtPlacedLights::Classify(
    const std::function<bool(const std::array<float, 3>&, float)>& effect_near) {
    u32 fills = 0;
    for (Light& each : lights) {
        const auto& colour = each.light.colour;
        const bool warm = colour[0] > WarmRatio * colour[2];
        each.fill = !(warm && effect_near(each.light.position, FixtureNear));
        fills += each.fill;
    }
    return fills;
}

int RtPlacedLights::Near(const std::array<float, 3>& position, float within) const {
    int best = -1;
    float best_d2 = within * within;
    for (size_t i = 0; i < lights.size(); ++i) {
        float d2 = 0.0f;
        for (size_t c = 0; c < 3; ++c) {
            const float d = lights[i].light.position[c] - position[c];
            d2 += d * d;
        }
        if (d2 < best_d2) {
            best_d2 = d2;
            best = int(i);
        }
    }
    return best;
}

} // namespace Vulkan
