// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_game_lights.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include "bbport_toggles.h"

namespace Vulkan {

namespace {

// Game version 01.09, addresses as in the patch files (image base 0x400000).
constexpr u64 PatchBase = 0x400000;
constexpr u64 RendererPointer = 0x5940dd8; // the renderer object
constexpr u64 RendererLights = 0x5870;     // in it: the light manager
constexpr u64 ManagerFirst = 0x18;         // in the manager: the lights' array, pointers
constexpr u64 ManagerEnd = 0x20;
constexpr u64 PointLightClass = 0x57b7670; // a point light's first word
// In a point light:
constexpr u64 LightDiffuse = 0x70;  // r g b (0-1), power
constexpr u64 LightSpecular = 0x80; // r g b (0-1), power
constexpr u64 LightSphere = 0x110;  // x y z, radius
// Its pulse, 7 floats: the shortest and the longest period (s), the lowest and the highest
// value, this period's length, the clock in it, the value now (it scales the colours).
constexpr u64 LightPulse = 0x144;

// The game's address range (src/runtime_memory.c).
constexpr u64 UserMin = 0x1000000000ull;
constexpr u64 UserMax = 0xfc00000000ull;
constexpr u32 MostLights = 2048;
constexpr size_t MostPoints = 512;
/// A remembered light this far from the camera is let go (m).
constexpr float RememberedFar = 400.0f;

bool GamePointer(u64 pointer) {
    return pointer >= UserMin && pointer < UserMax && (pointer & 7) == 0;
}

struct Raw {
    u64 address;
    float sphere[4], diffuse[4], specular[4], pulse[7];
};

struct Found {
    u32 points = 0, others = 0;
    Raw raw[MostPoints];
};

/// The game's memory is read while the game runs: a pointer may be stale. A fault ends the
/// read (runtime_fault_recover), so nothing here may own memory.
bool ReadList(const u8* image, Found& out) {
    sigjmp_buf recover;
    if (sigsetjmp(recover, 0)) {
        runtime_fault_recover = nullptr;
        return false;
    }
    runtime_fault_recover = &recover;
    bool ok = false;
    do {
        u64 renderer, manager, first, end;
        std::memcpy(&renderer, image + (RendererPointer - PatchBase), 8);
        if (!GamePointer(renderer)) {
            break;
        }
        std::memcpy(&manager, reinterpret_cast<const u8*>(renderer + RendererLights), 8);
        if (!GamePointer(manager)) {
            break;
        }
        std::memcpy(&first, reinterpret_cast<const u8*>(manager + ManagerFirst), 8);
        std::memcpy(&end, reinterpret_cast<const u8*>(manager + ManagerEnd), 8);
        if (!GamePointer(first) || !GamePointer(end) || end < first ||
            end - first > u64(MostLights) * 8) {
            break;
        }
        const u64 point_class =
            u64(reinterpret_cast<uintptr_t>(image)) + (PointLightClass - PatchBase);
        ok = true;
        for (u64 at = first; at < end; at += 8) {
            u64 light, light_class;
            std::memcpy(&light, reinterpret_cast<const u8*>(at), 8);
            if (!GamePointer(light)) {
                ok = false;
                break;
            }
            std::memcpy(&light_class, reinterpret_cast<const u8*>(light), 8);
            if (light_class != point_class) {
                ++out.others;
                continue;
            }
            if (out.points >= MostPoints) {
                continue;
            }
            Raw& raw = out.raw[out.points++];
            raw.address = light;
            const u8* p = reinterpret_cast<const u8*>(light);
            std::memcpy(raw.sphere, p + LightSphere, sizeof(raw.sphere));
            std::memcpy(raw.diffuse, p + LightDiffuse, sizeof(raw.diffuse));
            std::memcpy(raw.specular, p + LightSpecular, sizeof(raw.specular));
            std::memcpy(raw.pulse, p + LightPulse, sizeof(raw.pulse));
        }
    } while (false);
    runtime_fault_recover = nullptr;
    return ok;
}

bool Sane(const float* values, int count, float most) {
    for (int i = 0; i < count; ++i) {
        if (!std::isfinite(values[i]) || std::abs(values[i]) > most) {
            return false;
        }
    }
    return true;
}

float Apart(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

// An item's glow (RtGameLights::SpotSlack's note).
constexpr float ItemRadius = 1.5f;
constexpr std::array<float, 3> ItemColour{0.6667f, 0.6667f, 0.5882f};
constexpr float ItemPower = 2.4f;
constexpr float ItemPulseLow = 0.5f, ItemPulseHigh = 1.0f, ItemPulsePeriod = 1.875f;
constexpr float ItemLift = 0.45f;

std::filesystem::path TakenPath() {
    const char* config = std::getenv("BB_CONFIG");
    const std::filesystem::path dir = config && config[0]
                                          ? std::filesystem::path(config).parent_path()
                                          : std::filesystem::path{};
    return dir / "rt_items_taken.txt";
}

/// How near a light must be to stand for a remembered one.
float Slack(const RtGameLights::Light& remembered) {
    return remembered.spot ? RtGameLights::SpotSlack : 0.3f;
}

/// The game's pulse at `clock` of `period`: from the highest value down to the lowest at
/// half the period and back.
float PulseAt(const RtGameLights::Light& light) {
    if (light.pulse_period <= 0.0f) {
        return light.pulse_high;
    }
    const float x = light.pulse_clock / light.pulse_period;
    return light.pulse_high -
           (light.pulse_high - light.pulse_low) * (1.0f - std::abs(1.0f - 2.0f * x));
}

} // namespace

bool RtGameLights::Read(const std::array<float, 3>& camera) {
    const auto now = std::chrono::steady_clock::now();
    const float seconds =
        std::clamp(std::chrono::duration<float>(now - last_read).count(), 0.0f, 0.25f);
    last_read = now;
    // A loading screen: the lights remembered were the last area's.
    if (map_loads != runtime_map_loads) {
        map_loads = runtime_map_loads;
        lights.clear();
        AddSpots();
    }
    const u8* image = runtime_image(nullptr);
    static Found found; // large; the lamp records are made on one thread
    found.points = found.others = 0;
    if (!image || !ReadList(image, found)) {
        ++failures;
        if (!reported_failed && !reported_read && failures == 600) {
            reported_failed = true;
            std::printf("RT lamps: the game's light list cannot be read (not game version "
                        "01.09, or no map loaded yet): lamps the game has not drawn stay "
                        "dark\n");
        }
        return false;
    }
    std::vector<Light> next;
    next.reserve(found.points);
    for (u32 i = 0; i < found.points; ++i) {
        const Raw& raw = found.raw[i];
        if (!Sane(raw.sphere, 4, 1e5f) || raw.sphere[3] <= 0.01f || raw.sphere[3] > 1000.0f ||
            !Sane(raw.diffuse, 4, 1e3f) || !Sane(raw.specular, 4, 1e3f) ||
            !Sane(raw.pulse, 7, 1e3f)) {
            continue;
        }
        Light light;
        light.address = raw.address;
        light.position = {raw.sphere[0], raw.sphere[1], raw.sphere[2]};
        light.radius = raw.sphere[3];
        light.pulse_low = std::max(raw.pulse[2], 0.0f);
        light.pulse_high = std::max(raw.pulse[3], light.pulse_low);
        light.pulse_period = std::max(raw.pulse[4], 0.0f);
        light.pulse_clock = std::clamp(raw.pulse[5], 0.0f, light.pulse_period);
        light.pulse = std::max(raw.pulse[6], 0.0f);
        for (size_t c = 0; c < 3; ++c) {
            light.colour[c] = raw.diffuse[c] * raw.diffuse[c] * raw.diffuse[3] * light.pulse;
            light.specular[c] =
                raw.specular[c] * raw.specular[c] * raw.specular[3] * light.pulse;
            light.hue[c] = raw.diffuse[c] * raw.diffuse[c];
        }
        if (const float most = std::max({light.hue[0], light.hue[1], light.hue[2]});
            most > 1e-8f) {
            for (float& channel : light.hue) {
                channel /= most;
            }
        } else {
            light.hue = {};
        }
        std::copy_n(raw.diffuse, 4, light.diffuse_raw.begin());
        std::copy_n(raw.specular, 4, light.specular_raw.begin());
        light.first_position = light.position;
        light.power_most = raw.diffuse[3];
        if (raw.diffuse[3] > 1e-4f) {
            light.highlight_share = std::min(raw.specular[3] / raw.diffuse[3], 2.0f);
        }
        // The same object as before, or a new one where a remembered light stood.
        auto before = std::ranges::find(lights, light.address, &Light::address);
        if (before == lights.end()) {
            before = std::ranges::find_if(lights, [&](const Light& old) {
                return old.faded && Apart(old.position, light.position) < Slack(old);
            });
        }
        // The game makes a light where an item was found taken: it is there after all.
        if (std::abs(light.radius - ItemRadius) < 0.1f &&
            std::erase_if(taken, [&](const Spot& spot) {
                return Apart(spot.position, light.position) < SpotSlack;
            }) > 0) {
            SaveTaken();
        }
        if (before != lights.end()) {
            light.age = before->age + 1;
            light.spot = before->spot;
            light.spot_map = before->spot_map;
            light.power_most = std::max(light.power_most, before->power_most);
            if (raw.diffuse[3] <= 1e-4f) {
                light.highlight_share = before->highlight_share;
            }
            if (!before->faded) {
                light.first_position = before->first_position;
                light.still = before->still &&
                              Apart(light.position, light.first_position) < 0.05f;
            }
        }
        next.push_back(light);
    }
    // The lights that left the list: one the game had dimmed to nothing is remembered.
    size_t remembered = 0;
    for (const Light& old : lights) {
        if (std::ranges::find(next, old.address, &Light::address) != next.end() ||
            std::ranges::any_of(next, [&](const Light& light) {
                return Apart(light.position, old.position) < Slack(old);
            })) {
            continue;
        }
        Light light = old;
        if (!old.faded) {
            if (!old.still || old.age < SettledReads || old.power_most <= 0.0f ||
                old.diffuse_raw[3] > FadedShare * old.power_most) {
                continue;
            }
            light.faded = true;
            light.near_reads = 0;
            light.colour = light.specular = {};
            light.diffuse_raw[3] = light.specular_raw[3] = 0.0f;
        }
        const float away = Apart(light.position, camera);
        light.near_reads = away < NearMetres ? light.near_reads + 1 : 0;
        if (light.near_reads >= NearReads) {
            if (light.spot) {
                taken.push_back({light.spot_map, light.position});
                SaveTaken();
            }
            continue;
        }
        if ((away > RememberedFar && !light.spot) || ++remembered > MostRemembered) {
            continue;
        }
        ++light.age;
        if (light.pulse_period > 0.0f) {
            light.pulse_clock = std::fmod(light.pulse_clock + seconds, light.pulse_period);
        }
        light.pulse = PulseAt(light);
        next.push_back(light);
    }
    lights = std::move(next);
    others = found.others;
    if (!reported_read) {
        reported_read = true;
        std::printf("RT lamps: the game's light list is read: %zu point lights, %u of other "
                    "kinds\n",
                    lights.size(), others);
    }
    return true;
}

void RtGameLights::SetSpots(std::vector<Spot> all) {
    spots = std::move(all);
    std::erase_if(lights, [](const Light& light) { return light.spot && light.faded; });
    AddSpots();
}

void RtGameLights::AddSpots() {
    if (!taken_loaded) {
        taken_loaded = true;
        LoadTaken();
    }
    u32 added = 0;
    for (size_t i = 0; i < spots.size(); ++i) {
        const Spot& spot = spots[i];
        const std::array<float, 3> at{spot.position[0], spot.position[1] + ItemLift,
                                      spot.position[2]};
        const auto here = [&](const std::array<float, 3>& other) {
            return Apart(other, at) < SpotSlack;
        };
        if (std::ranges::any_of(lights, here, &Light::position) ||
            std::ranges::any_of(taken, [&](const Spot& gone) {
                return gone.map == spot.map && here(gone.position);
            })) {
            continue;
        }
        Light light;
        light.address = i + 1; // no object's: below the game's addresses
        light.position = light.first_position = at;
        light.radius = ItemRadius;
        for (size_t c = 0; c < 3; ++c) {
            light.hue[c] = ItemColour[c] * ItemColour[c] / (ItemColour[0] * ItemColour[0]);
        }
        light.diffuse_raw = {ItemColour[0], ItemColour[1], ItemColour[2], 0.0f};
        light.specular_raw = light.diffuse_raw;
        light.power_most = ItemPower;
        light.pulse_low = ItemPulseLow;
        light.pulse_high = ItemPulseHigh;
        light.pulse_period = ItemPulsePeriod;
        // Not every item pulses in step.
        light.pulse_clock = std::fmod(float(i) * 0.37f, ItemPulsePeriod);
        light.faded = light.spot = true;
        light.spot_map = spot.map;
        light.age = SettledReads;
        lights.push_back(light);
        ++added;
    }
    if (!spots.empty()) {
        std::printf("RT lamps: items: %zu in the loaded maps' files, %u remembered as glows the "
                    "game has not made yet, %zu found taken before\n",
                    spots.size(), added, taken.size());
    }
}

void RtGameLights::LoadTaken() {
    FILE* file = std::fopen(TakenPath().string().c_str(), "r");
    if (!file) {
        return;
    }
    char line[128];
    while (std::fgets(line, sizeof(line), file)) {
        Spot spot;
        if (std::sscanf(line, "%u %f %f %f", &spot.map, &spot.position[0], &spot.position[1],
                        &spot.position[2]) == 4) {
            taken.push_back(spot);
        }
    }
    std::fclose(file);
}

void RtGameLights::SaveTaken() const {
    FILE* file = std::fopen(TakenPath().string().c_str(), "w");
    if (!file) {
        return;
    }
    std::fprintf(file, "# bbport: items found taken (no glow where the map's files place an "
                       "item). Written by the game; safe to delete.\n# <map> <x y z>\n");
    for (const Spot& spot : taken) {
        std::fprintf(file, "%u %.3f %.3f %.3f\n", spot.map, spot.position[0], spot.position[1],
                     spot.position[2]);
    }
    std::fclose(file);
}

const RtGameLights::Light* RtGameLights::Near(const std::array<float, 3>& position,
                                              float within) const {
    const Light* best = nullptr;
    for (const Light& light : lights) {
        if (const float d = Apart(light.position, position); d < within) {
            within = d;
            best = &light;
        }
    }
    return best;
}

} // namespace Vulkan
