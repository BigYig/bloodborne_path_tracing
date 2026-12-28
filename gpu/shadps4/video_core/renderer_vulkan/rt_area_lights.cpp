// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_area_lights.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <system_error>

#include "bbport_area_lights.h"
#include "bbport_settings.h"
#include "video_core/renderer_vulkan/rt_geometry_cache.h"

namespace Vulkan {

namespace {

/// The picked point (where the probe met the picked mesh) and the unit vector from it toward
/// the camera it was seen from, with the distance to that camera.
struct Picked {
    std::array<float, 3> hit{}, toward{};
    float distance = 0.0f;
};
Picked PickedPoint() {
    const auto& s = BbSettings::Get();
    Picked p;
    float length2 = 0.0f;
    for (size_t k = 0; k < 3; ++k) {
        p.hit[k] = s.rt_probe_hit[k];
        p.toward[k] = s.rt_probe_eye[k] - p.hit[k];
        length2 += p.toward[k] * p.toward[k];
    }
    p.distance = std::sqrt(length2);
    for (size_t k = 0; k < 3; ++k) {
        p.toward[k] = p.distance > 1e-4f ? p.toward[k] / p.distance : 0.0f;
    }
    return p;
}

/// Where a light placed at the picked point goes: SurfaceGap toward the camera (off the
/// surface).
std::array<float, 3> PlacedSpot() {
    const Picked p = PickedPoint();
    const float step = std::min(RtAreaLights::SurfaceGap, 0.5f * p.distance);
    return {p.hit[0] + p.toward[0] * step, p.hit[1] + p.toward[1] * step,
            p.hit[2] + p.toward[2] * step};
}

float Distance2(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz;
}

/// A light's values within its kind's bounds.
void Clamp(RtAreaSettings::Light& light) {
    const float offset = light.distant ? RtAreaLights::DistantOffsetMax : RtAreaLights::OffsetMax;
    for (float& v : light.offset) {
        v = std::clamp(v, -offset, offset);
    }
    light.intensity = std::max(light.intensity, 0.01f);
    light.beam = light.beam && light.panel;
    light.spread = std::clamp(std::isfinite(light.spread) ? light.spread : 1.0f, 0.0f,
                              RtAreaSettings::BeamSpreadMax);
    light.beam_tilt = light.beam && std::isfinite(light.beam_tilt)
                         ? std::clamp(light.beam_tilt, -RtAreaSettings::BeamTiltMax,
                                      RtAreaSettings::BeamTiltMax)
                         : 0.0f;
    light.reach = light.distant ? std::clamp(light.reach, RtAreaLights::DistantReachMin,
                                             RtAreaLights::DistantReachMax)
                                : std::clamp(light.reach, 0.1f,
                                             light.beam ? RtAreaLights::BeamReachMax
                                                        : RtAreaLights::ReachMax);
    // An area light: its size within its kind's bounds, its facing made unit length (a zero or
    // non-finite vector from the menu or the file faces +z), its turn about that wrapped to
    // -180..180 degrees (0 if not finite).
    const float most = light.distant ? RtAreaLights::DistantPanelMax : RtAreaLights::PanelMax;
    light.width = std::clamp(std::isfinite(light.width) ? light.width : 1.0f,
                             RtAreaLights::PanelMin, most);
    light.height = std::clamp(std::isfinite(light.height) ? light.height : 1.0f,
                              RtAreaLights::PanelMin, most);
    float length2 = 0.0f;
    for (const float v : light.facing) {
        length2 += v * v;
    }
    if (!(length2 > 1e-8f) || !std::isfinite(length2)) {
        light.facing = {0.0f, 0.0f, 1.0f};
    } else {
        const float length = std::sqrt(length2);
        for (float& v : light.facing) {
            v /= length;
        }
    }
    light.turn = std::isfinite(light.turn)
                     ? light.turn - 360.0f * std::round(light.turn / 360.0f)
                     : 0.0f;
}

/// The direction a new area light's lit face looks. One kept with a mesh faces out of the
/// clicked surface (the probe's normal, else toward the camera), like a window or a ceiling
/// panel. A long distance light floats off the surface toward the camera and faces the
/// clicked point.
std::array<float, 3> PlacedFacing(bool distant) {
    const auto& s = BbSettings::Get();
    const Picked p = PickedPoint();
    if (distant) {
        return {-p.toward[0], -p.toward[1], -p.toward[2]};
    }
    const std::array<float, 3> normal{s.rt_probe_normal[0], s.rt_probe_normal[1],
                                      s.rt_probe_normal[2]};
    const float n2 = normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2];
    return n2 > 0.25f ? normal : p.toward;
}

/// Describes a panel's geometry for the log, with spread and tilt for beams.
std::string PanelText(const RtAreaSettings::Light& light) {
    if (!light.panel) {
        return {};
    }
    char text[200];
    const int length = std::snprintf(
        text, sizeof(text), ", %s %.2f x %.2f m facing (%.2f %.2f %.2f) turned %.0f deg",
        light.beam ? "a beam" : "an area light", light.width, light.height, light.facing[0],
        light.facing[1], light.facing[2], light.turn);
    if (light.beam && length > 0 && size_t(length) < sizeof(text)) {
        std::snprintf(text + length, sizeof(text) - size_t(length),
                      ", spread %.2f deg, tilt %.2f deg", light.spread, light.beam_tilt);
    }
    return text;
}

std::string AreaText(u32 map) {
    char text[48];
    if (map == 0) {
        return "area 0 (every area)";
    }
    std::snprintf(text, sizeof(text), "area %u (m%02u_%02u)", map, map / 100, map % 100);
    return text;
}

} // namespace

RtAreaLights::RtAreaLights(RtAreaSettings& store_, const RtGeometryCache& cache_)
    : store{store_}, cache{cache_} {
    TakeOverFromMeshMarks();
}

void RtAreaLights::TakeOverFromMeshMarks() {
    const auto path = RtAreaSettings::SettingsDirectory() / "rt_mesh_marks.txt";
    FILE* file = std::fopen(path.string().c_str(), "r");
    if (!file) {
        return;
    }
    // "placed-light <x y z> <intensity> <reach> <r g b> [offset <x y z>] at <placement key>";
    // every other line stays in that file as it is.
    std::vector<std::string> rest;
    std::vector<Light> taken;
    char line[512];
    while (std::fgets(line, sizeof(line), file)) {
        if (std::strncmp(line, "placed-light ", 13) != 0) {
            // The old header line about these lights goes with them.
            if (std::strncmp(line, "# a light placed on a mesh", 26) != 0) {
                rest.emplace_back(line);
            }
            continue;
        }
        const char* text = line + 13;
        Light light;
        int after = 0;
        if (std::sscanf(text, "%f %f %f %f %f %f %f %f %n", &light.position[0],
                        &light.position[1], &light.position[2], &light.intensity, &light.reach,
                        &light.colour[0], &light.colour[1], &light.colour[2], &after) != 8 ||
            light.intensity <= 0.0f || light.reach <= 0.0f) {
            rest.emplace_back(line);
            continue;
        }
        if (int more = 0;
            std::strncmp(text + after, "offset ", 7) == 0 &&
            std::sscanf(text + after + 7, "%f %f %f %n", &light.offset[0], &light.offset[1],
                        &light.offset[2], &more) == 3) {
            after += 7 + more;
        }
        std::string key = text + after;
        while (!key.empty() && (key.back() == '\n' || key.back() == '\r' || key.back() == ' ')) {
            key.pop_back();
        }
        if (!key.starts_with("at ")) {
            rest.emplace_back(line);
            continue;
        }
        light.mesh = std::move(key);
        taken.push_back(std::move(light));
    }
    std::fclose(file);
    if (taken.empty()) {
        return;
    }
    // They become area 0's lights and serve every area. One already there (from an earlier
    // take-over that could not rewrite the marks file) is not added twice.
    size_t added = 0;
    {
        auto& everywhere = store.Ensure(0).lights;
        for (auto& light : taken) {
            const bool known = std::ranges::any_of(everywhere, [&](const Light& other) {
                return !other.distant && other.mesh == light.mesh &&
                       Distance2(other.position, light.position) < 2e-3f * 2e-3f;
            });
            if (!known) {
                light.id = store.NewLightId();
                everywhere.push_back(light);
                ++added;
            }
        }
    }
    store.TouchLights();
    if (!store.Save()) {
        std::printf("RT lights: %zu placed lights of %s serve as area 0's this run, but "
                    "rt_areas.txt could not be written: they stay in that file\n",
                    taken.size(), path.string().c_str());
        return;
    }
    // The marks file as it was, then the file without the lights.
    auto backup = path;
    backup += ".orig";
    std::error_code error;
    std::filesystem::copy_file(path, backup, std::filesystem::copy_options::overwrite_existing,
                               error);
    FILE* out = error ? nullptr : std::fopen(path.string().c_str(), "w");
    if (!out) {
        std::printf("RT lights: %zu placed lights of %s are in rt_areas.txt now (%zu new there), "
                    "but that file could not be rewritten without them (%s)\n",
                    taken.size(), path.string().c_str(), added,
                    error ? "no copy of it could be made" : "it cannot be written");
        return;
    }
    for (const auto& text : rest) {
        std::fputs(text.c_str(), out);
    }
    std::fclose(out);
    std::printf("RT lights: %zu placed lights taken over from %s into rt_areas.txt as area 0's "
                "(they serve every area, as before; %zu new there). That file as it was: %s\n",
                taken.size(), path.string().c_str(), added, backup.string().c_str());
}

RtAreaLights::Light* RtAreaLights::At(const Ref& ref) const {
    RtAreaSettings::Area* a = store.Find(ref.map);
    return a && ref.index < a->lights.size() ? &a->lights[ref.index] : nullptr;
}

RtAreaLights::Light* RtAreaLights::Find(int id, Ref* ref) const {
    if (id < 0) {
        return nullptr;
    }
    for (auto& a : store.Areas()) {
        for (size_t i = 0; i < a.lights.size(); ++i) {
            if (a.lights[i].id == id) {
                if (ref) {
                    *ref = {a.map, u32(i)};
                }
                return &a.lights[i];
            }
        }
    }
    return nullptr;
}

void RtAreaLights::Rebuild() {
    groups.clear();
    group_of.clear();
    distant.clear();
    // Area 0's, then the area's own (while the area is not known: area 0's alone).
    const u32 maps[2] = {0u, area};
    for (int m = 0; m < (area != 0 ? 2 : 1); ++m) {
        const u32 map = maps[m];
        const RtAreaSettings::Area* a = store.Find(map);
        if (!a) {
            continue;
        }
        for (u32 i = 0; i < a->lights.size(); ++i) {
            const Light& light = a->lights[i];
            if (light.distant) {
                distant.push_back({map, i});
                continue;
            }
            const auto [it, fresh] = group_of.try_emplace(light.mesh, int(groups.size()));
            if (fresh) {
                groups.push_back({light.mesh, {}});
            }
            groups[size_t(it->second)].lights.push_back({map, i});
        }
    }
    // Every entry's placement against the new groups.
    entry_group.assign(RtMeshMarks::Entries, -1);
    entry_states.assign(RtMeshMarks::Entries, ~0ull);
    built_version = store.LightsVersion();
    built_area = area;
    built_generation = cache.Generation();
    if (log_lines < 200) {
        ++log_lines;
        size_t with_mesh = 0;
        for (const auto& g : groups) {
            with_mesh += g.lights.size();
        }
        std::printf("RT lights: %s: %zu lights kept with %zu meshes and %zu long distance "
                    "lights to light with (area 0's among them)\n",
                    AreaText(area).c_str(), with_mesh, groups.size(), distant.size());
    }
}

void RtAreaLights::Requests(int picked) {
    auto& s = BbSettings::Get();
    const int action = s.rt_pin_action.exchange(0);
    if (action == 0) {
        return;
    }
    const float intensity = s.rt_light_intensity;
    const float reach = s.rt_light_reach;
    const std::array<float, 3> colour{s.rt_light_r, s.rt_light_g, s.rt_light_b};
    const int target = s.rt_pin_target;
    // 4: a new light at the picked point, kept with the picked mesh's placement (it comes and
    // goes with that mesh); 16: a new long distance light there, kept with the area alone. Both
    // take the sliders' values and go to the area being played (0 while it is not known).
    if ((action & (4 | 16)) != 0 && picked >= 0 && s.rt_probe_hit_valid != 0) {
        Light light;
        light.distant = (action & 16) != 0;
        light.position = PlacedSpot();
        light.intensity = intensity;
        light.reach = reach;
        light.colour = colour;
        light.panel = s.rt_light_panel != 0;
        light.beam = s.rt_light_panel == 2;
        light.spread = s.rt_light_spread;
        light.beam_tilt = s.rt_light_beam_tilt;
        light.width = s.rt_light_width;
        light.height = s.rt_light_height;
        light.facing = PlacedFacing((action & 16) != 0);
        Clamp(light);
        bool place = true;
        if (light.distant) {
            const Picked p = PickedPoint();
            const float pull = std::min(DistantPull * light.reach, 0.5f * p.distance);
            for (size_t k = 0; k < 3; ++k) {
                light.offset[k] = p.toward[k] * pull;
            }
            if (distant.size() >= DistantMax) {
                place = false;
                std::printf("RT lights: no more long distance lights here: %s has %zu, the most "
                            "that get a place among the lamps before every other\n",
                            AreaText(area).c_str(), distant.size());
            }
        } else {
            light.mesh = RtMeshMarks::PlacementKeyOf(cache, u32(picked));
            place = !light.mesh.empty();
        }
        if (place) {
            light.id = store.NewLightId();
            store.Ensure(area).lights.push_back(light);
            store.TouchLights();
            store.Save();
            std::printf("RT lights: light %d placed in %s at (%.3f %.3f %.3f)%s%s%s: intensity "
                        "%.2f, reach %.1f m, colour (%.2f %.2f %.2f), offset (%.2f %.2f %.2f)\n",
                        light.id, AreaText(area).c_str(), light.position[0], light.position[1],
                        light.position[2],
                        light.distant ? ", a long distance light" : ", kept with mesh ",
                        light.distant ? "" : light.mesh.c_str(), PanelText(light).c_str(),
                        light.intensity, light.reach, light.colour[0], light.colour[1],
                        light.colour[2], light.offset[0], light.offset[1], light.offset[2]);
        }
    }
    // 8: the menu's light removed.
    if (Ref ref; (action & 8) != 0 && Find(target, &ref)) {
        auto& lights = store.Find(ref.map)->lights;
        lights.erase(lights.begin() + ref.index);
        store.TouchLights();
        store.Save();
        std::printf("RT lights: light %d removed from %s\n", target, AreaText(ref.map).c_str());
    }
    // 32: the menu's light, one of area 0's (it serves every area), kept for this area alone.
    if (Ref ref; (action & 32) != 0 && area != 0 && Find(target, &ref) && ref.map == 0) {
        const Light light = *At(ref);
        auto& from = store.Find(0)->lights;
        from.erase(from.begin() + ref.index);
        store.Ensure(area).lights.push_back(light);
        store.TouchLights();
        store.Save();
        std::printf("RT lights: light %d is kept for %s alone now (it was area 0's: every "
                    "area's)\n",
                    target, AreaText(area).c_str());
    }
    // 1 applies the sliders to the menu's light live (every change while dragging), 2 saves at
    // the drag's end. The lamps read the values each frame (Lights).
    if (Light* light = (action & 3) != 0 ? Find(target) : nullptr) {
        if ((action & 1) != 0) {
            light->intensity = intensity;
            light->reach = reach;
            light->colour = colour;
            light->offset = {s.rt_light_x, s.rt_light_y, s.rt_light_z};
            light->panel = s.rt_light_panel != 0;
            light->beam = s.rt_light_panel == 2;
            light->spread = s.rt_light_spread;
            light->beam_tilt = s.rt_light_beam_tilt;
            light->width = s.rt_light_width;
            light->height = s.rt_light_height;
            light->facing = {s.rt_light_facing[0], s.rt_light_facing[1], s.rt_light_facing[2]};
            light->turn = s.rt_light_turn;
            Clamp(*light);
        }
        if ((action & 2) != 0) {
            store.Save();
            std::printf("RT lights: light %d intensity %.2f, reach %.1f m, colour (%.2f %.2f "
                        "%.2f), offset (%.2f %.2f %.2f)%s\n",
                        target, light->intensity, light->reach, light->colour[0],
                        light->colour[1], light->colour[2], light->offset[0], light->offset[1],
                        light->offset[2], PanelText(*light).c_str());
        }
    }
}

void RtAreaLights::Publish(int picked) {
    auto& s = BbSettings::Get();
    const Light* selected = nullptr;
    Ref selected_ref;
    int on_mesh = 0;
    // The light whose marker ("Show lamps") the right-click landed on, or the one chosen in the
    // menu's list, wherever it shines (the overlay's rt_pin_pick); else the one placed nearest
    // the clicked point: a light kept with the picked mesh, or a long distance light.
    if (const int pick = s.rt_pin_pick.load(); pick >= 0) {
        selected = Find(pick, &selected_ref);
    }
    const Group* group = nullptr;
    if (picked >= 0 && !groups.empty()) {
        const auto it = group_of.find(RtMeshMarks::PlacementKeyOf(cache, u32(picked)));
        group = it == group_of.end() ? nullptr : &groups[size_t(it->second)];
        on_mesh = group ? int(group->lights.size()) : 0;
    }
    if (!selected && picked >= 0 && s.rt_probe_hit_valid != 0) {
        const auto spot = PlacedSpot();
        float best = Select * Select;
        const auto consider = [&](const Ref& ref) {
            const Light* light = At(ref);
            if (const float d2 = light ? Distance2(light->position, spot) : best; d2 < best) {
                best = d2;
                selected = light;
                selected_ref = ref;
            }
        };
        if (group) {
            for (const Ref& ref : group->lights) {
                consider(ref);
            }
        }
        for (const Ref& ref : distant) {
            consider(ref);
        }
    }
    // The values before the id: the menu seeds its sliders once it sees a new id.
    if (selected) {
        s.rt_probe_pin_intensity = selected->intensity;
        s.rt_probe_pin_reach = selected->reach;
        s.rt_probe_pin_r = selected->colour[0];
        s.rt_probe_pin_g = selected->colour[1];
        s.rt_probe_pin_b = selected->colour[2];
        s.rt_probe_pin_x = selected->offset[0];
        s.rt_probe_pin_y = selected->offset[1];
        s.rt_probe_pin_z = selected->offset[2];
        s.rt_probe_pin_distant = selected->distant ? 1 : 0;
        s.rt_probe_pin_panel = selected->beam ? 2 : selected->panel ? 1 : 0;
        s.rt_probe_pin_spread = selected->spread;
        s.rt_probe_pin_beam_tilt = selected->beam_tilt;
        s.rt_probe_pin_width = selected->width;
        s.rt_probe_pin_height = selected->height;
        s.rt_probe_pin_turn = selected->turn;
        for (size_t k = 0; k < 3; ++k) {
            s.rt_probe_pin_facing[k] = selected->facing[k];
            s.rt_probe_pin_at[k] = selected->position[k] + selected->offset[k];
        }
        s.rt_probe_pin_area = int(selected_ref.map);
    }
    s.rt_probe_pins = on_mesh;
    s.rt_probe_pin = selected ? selected->id : -1;
    // The counts: every area's, this area's own, area 0's, the long distance lights lit here.
    int all = 0, here = 0, everywhere = 0;
    for (const auto& a : store.Areas()) {
        all += int(a.lights.size());
        here += a.map == area && area != 0 ? int(a.lights.size()) : 0;
        everywhere += a.map == 0 ? int(a.lights.size()) : 0;
    }
    s.rt_pin_count = all;
    s.rt_pin_here = here;
    s.rt_pin_everywhere = everywhere;
    s.rt_pin_distant = int(distant.size());
    s.rt_pin_area = int(area);
    // The long distance lights for the menu's list.
    std::vector<BbAreaLights::Item> items;
    for (const Ref& ref : distant) {
        if (const Light* light = At(ref)) {
            BbAreaLights::Item item;
            item.id = light->id;
            item.area = ref.map;
            for (size_t k = 0; k < 3; ++k) {
                item.position[k] = light->position[k] + light->offset[k];
                item.colour[k] = light->colour[k];
            }
            item.intensity = light->intensity;
            item.reach = light->reach;
            item.panel = light->panel;
            item.beam = light->beam;
            item.width = light->width;
            item.height = light->height;
            items.push_back(item);
        }
    }
    auto& shared = BbAreaLights::Get();
    std::scoped_lock lock{shared.mutex};
    shared.distant = std::move(items);
}

void RtAreaLights::Record() {
    if (const u32 map = cache.Map(); map != 0) {
        area = map;
    }
    const int picked = BbSettings::Get().rt_probe_entry;
    Requests(picked);
    if (built_version != store.LightsVersion() || built_area != area ||
        built_generation != cache.Generation()) {
        Rebuild();
    }
    // An entry's placement decides its lights. It is looked up again when its slot was reused
    // or its box came back (as for the mesh marks, RtMeshMarks::StateOf).
    if (!groups.empty()) {
        const auto entries = cache.Entries();
        const size_t count = std::min<size_t>(entries.size(), RtMeshMarks::Entries);
        for (u32 i = 0; i < count; ++i) {
            const auto& e = entries[i];
            const u64 state = u64(e.serial) << 1 | (e.bounded ? 1u : 0u);
            if (state == entry_states[i]) {
                continue;
            }
            entry_states[i] = state;
            const auto it = group_of.find(RtMeshMarks::PlacementKeyOf(cache, i));
            entry_group[i] = it == group_of.end() ? -1 : it->second;
        }
    }
    Publish(picked);
}

std::vector<RtMeshMarks::PointLightAt> RtAreaLights::Lights() const {
    std::vector<RtMeshMarks::PointLightAt> out;
    const auto add = [&](const Light& light, u32 entry) {
        out.push_back({entry,
                       {light.position[0] + light.offset[0], light.position[1] + light.offset[1],
                        light.position[2] + light.offset[2]},
                       light.intensity,
                       light.reach,
                       {light.colour[0] * light.intensity, light.colour[1] * light.intensity,
                        light.colour[2] * light.intensity},
                       0.0f,
                       true,
                       light.id,
                       light.distant,
                       light.panel,
                       light.width,
                       light.height,
                       light.facing,
                       light.turn,
                       light.beam,
                       light.spread,
                       light.beam_tilt});
    };
    // The long distance lights first: RtBounce gives the first DistantMax of them their slots
    // before every other lamp.
    for (const Ref& ref : distant) {
        if (const Light* light = At(ref)) {
            add(*light, 0);
        }
    }
    if (groups.empty() || entry_group.empty()) {
        return out;
    }
    const auto entries = cache.Entries();
    const size_t count = std::min<size_t>(entries.size(), entry_group.size());
    std::vector<u8> lit(groups.size(), 0); // a placement cached twice lights once
    for (u32 i = 0; i < count; ++i) {
        const int group = entry_group[i];
        if (group < 0 || lit[size_t(group)]) {
            continue;
        }
        const auto& e = entries[i];
        if (!e.bounded || e.evicted || e.dynamic || e.gone || e.probation) {
            continue;
        }
        lit[size_t(group)] = 1;
        for (const Ref& ref : groups[size_t(group)].lights) {
            if (const Light* light = At(ref)) {
                add(*light, i);
            }
        }
    }
    return out;
}

} // namespace Vulkan
