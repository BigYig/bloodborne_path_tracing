// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_movable_objects.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <fmt/format.h>
#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/rt_map_files.h"

namespace Vulkan {

namespace {

/// An .objbnd's animations: its .anibnd holds at least one animation (.hkx) besides the
/// skeleton. Some objects carry an .anibnd with the skeleton alone and never move.
bool Animated(const std::vector<RtMapFiles::BinderFile>& contents) {
    for (const auto& file : contents) {
        if (!file.name.ends_with(".anibnd")) {
            continue;
        }
        std::vector<u8> inner;
        std::vector<RtMapFiles::BinderFile> animations;
        if (!RtMapFiles::Inflate(file.data, inner) || !RtMapFiles::ParseBinder(inner, animations)) {
            continue;
        }
        if (std::ranges::any_of(animations, [](const RtMapFiles::BinderFile& animation) {
                return animation.name.ends_with(".hkx") && !animation.name.starts_with("skeleton");
            })) {
            return true;
        }
    }
    return false;
}

} // namespace

RtMovableObjects::~RtMovableObjects() {
    // The worker locks `mutex`, so it is stopped and joined before the members go.
    worker = {};
}

bool RtMovableObjects::ReadGameFile(const std::string& guest, std::vector<u8>& out) {
    char host[1024];
    if (runtime_file_translate(guest.c_str(), host, sizeof(host)) != 0) {
        return false;
    }
    std::ifstream file(host, std::ios::binary | std::ios::ate);
    if (!file) {
        return false;
    }
    const std::streamoff size = file.tellg();
    if (size <= 0 || size > (1ll << 31)) {
        return false;
    }
    std::vector<u8> raw(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(raw.data()), size)) {
        return false;
    }
    return RtMapFiles::Inflate(raw, out);
}

bool RtMovableObjects::Pump(bool wanted) {
    std::vector<std::string> maps;
    if (wanted) {
        char names[8][16];
        const u32 count = runtime_loaded_maps(names, 8);
        for (u32 i = 0; i < count; ++i) {
            maps.emplace_back(names[i], strnlen(names[i], sizeof(names[i])));
        }
    }
    bool changed = false;
    if (maps != current_maps) {
        current_maps = maps;
        worker = {}; // a parse of the old set stops
        {
            std::scoped_lock lock{mutex};
            parsed.reset();
        }
        if (maps.empty()) {
            changed = !table.empty();
            table = {};
            return changed;
        }
        worker = std::jthread([this, maps](std::stop_token stop) { Worker(stop, maps); });
    }
    std::optional<Table> ready;
    {
        std::scoped_lock lock{mutex};
        ready = std::exchange(parsed, std::nullopt);
    }
    if (ready) {
        table = std::move(*ready);
        changed = true;
    }
    return changed;
}

const RtMovableObjects::Mesh* RtMovableObjects::Find(u32 index_count, u32 vertices) const {
    const auto it = table.meshes.find(index_count);
    if (it == table.meshes.end()) {
        return nullptr;
    }
    for (const auto& mesh : it->second) {
        const u32 slack = mesh.lod == 0 ? std::max(8u, mesh.vertices / 50) : mesh.vertices / 2;
        if (vertices <= mesh.vertices && vertices + slack >= mesh.vertices) {
            return &mesh;
        }
    }
    return nullptr;
}

bool RtMovableObjects::Placed(const Mesh& mesh, const std::array<float, 3>& min,
                              const std::array<float, 3>& max) const {
    if (mesh.model_id >= table.models.size()) {
        return false;
    }
    for (const auto& placement : table.models[mesh.model_id]) {
        // The box's nearest point to the placement's origin.
        float d[3];
        for (int i = 0; i < 3; ++i) {
            d[i] = std::max({min[i] - placement.origin[i], 0.0f, placement.origin[i] - max[i]});
        }
        if (std::sqrt(d[0] * d[0] + d[2] * d[2]) <= placement.reach + PlacedSlack &&
            d[1] <= placement.reach + LiftTravel) {
            return true;
        }
    }
    return false;
}

void RtStandingMap::Pump() {
    char names[8][16];
    const u32 count = runtime_loaded_maps(names, 8);
    for (u32 i = 0; i < count; ++i) {
        const std::string name(names[i], strnlen(names[i], sizeof(names[i])));
        const auto known =
            std::ranges::find_if(maps, [&](const Map& map) { return map.name == name; });
        if (known != maps.end()) {
            // Opened again: now the most recent (the cap drops the oldest).
            std::rotate(known, known + 1, maps.end());
        } else if (std::ranges::find(pending, name) == pending.end()) {
            pending.push_back(name);
        }
    }
    {
        std::scoped_lock lock{mutex};
        if (parsed) {
            std::printf("RT area: map %u (%s) known: %zu object placements\n", parsed->id,
                        parsed->name.c_str(), parsed->points.size());
            maps.push_back(std::move(*parsed));
            parsed.reset();
            reading = false;
            if (maps.size() > KnownMaps) {
                maps.erase(maps.begin());
            }
        }
    }
    if (!reading && !pending.empty()) {
        reading = true;
        worker = std::jthread([this, name = pending.front()](std::stop_token) {
            Map map{.name = name};
            unsigned aa = 0, bb = 0;
            std::sscanf(name.c_str(), "m%2u_%2u", &aa, &bb);
            map.id = aa * 100 + bb;
            std::vector<u8> msb;
            std::vector<RtMapFiles::Part> parts;
            if (RtMovableObjects::ReadGameFile(
                    "/app0/dvdroot_ps4/map/mapstudio/" + name + ".msb.dcx", msb) &&
                RtMapFiles::ParseMsbParts(msb, parts)) {
                for (const auto& part : parts) {
                    if (part.kind == RtMapFiles::Part::Kind::Object) {
                        map.points.push_back(part.position);
                    }
                }
            }
            std::scoped_lock lock{mutex};
            parsed = std::move(map);
        });
        pending.erase(pending.begin());
    }
}

u32 RtStandingMap::At(const std::array<float, 3>& at, u32 current) const {
    u32 best = 0, best_count = 0, current_count = 0;
    for (const auto& map : maps) {
        u32 within = 0;
        for (const auto& p : map.points) {
            const float dx = p[0] - at[0], dy = p[1] - at[1], dz = p[2] - at[2];
            within += dx * dx + dy * dy + dz * dz <= Reach * Reach ? 1 : 0;
        }
        if (map.id == current) {
            current_count = std::max(current_count, within);
        }
        if (within > best_count) {
            best = map.id;
            best_count = within;
        }
    }
    if (best_count < MinObjects) {
        return 0;
    }
    return current != 0 && current_count * 2 >= best_count ? current : best;
}

void RtMovableObjects::Worker(std::stop_token stop, std::vector<std::string> maps) {
    const auto start = std::chrono::steady_clock::now();
    struct Model {
        u32 placements = 0;
        bool event = false;
        std::vector<std::array<float, 4>> origins; ///< position, largest scale
    };
    std::map<std::string, Model> models;
    for (const auto& map : maps) {
        if (stop.stop_requested()) {
            return;
        }
        std::vector<u8> msb;
        std::vector<RtMapFiles::Part> parts;
        if (!ReadGameFile("/app0/dvdroot_ps4/map/mapstudio/" + map + ".msb.dcx", msb) ||
            !RtMapFiles::ParseMsbParts(msb, parts)) {
            std::printf("RT movable: %s.msb.dcx missing or did not parse\n", map.c_str());
            continue;
        }
        for (const auto& part : parts) {
            if (part.kind != RtMapFiles::Part::Kind::Object || part.model.size() < 2) {
                continue;
            }
            auto& model = models[part.model];
            ++model.placements;
            model.event |= part.entity_id > 0;
            const float scale = std::max({std::abs(part.scale[0]), std::abs(part.scale[1]),
                                          std::abs(part.scale[2])});
            model.origins.push_back({part.position[0], part.position[1], part.position[2], scale});
        }
    }
    Table result;
    u32 binders = 0, animated = 0, placements = 0, event_placements = 0, meshes = 0;
    std::string listing;
    for (const auto& [name, model] : models) {
        if (stop.stop_requested()) {
            return;
        }
        std::vector<u8> archive;
        std::vector<RtMapFiles::BinderFile> contents;
        if (!ReadGameFile("/app0/dvdroot_ps4/obj/" + name + ".objbnd.dcx", archive) ||
            !RtMapFiles::ParseBinder(archive, contents)) {
            continue;
        }
        ++binders;
        if (!Animated(contents)) {
            continue;
        }
        // The intact model ("<model>.flver"; a breakable's pieces are "<model>_1.flver").
        const auto main = std::ranges::find_if(contents, [&](const RtMapFiles::BinderFile& file) {
            return file.name == name + ".flver";
        });
        std::vector<u8> flver;
        std::vector<RtMapFiles::Mesh> parsed_meshes;
        if (main == contents.end() || !RtMapFiles::Inflate(main->data, flver) ||
            !RtMapFiles::ParseFlverMeshes(flver, parsed_meshes)) {
            std::printf("RT movable: %s did not parse\n", name.c_str());
            continue;
        }
        // Its reach: the farthest vertex from its origin (model space, bind pose).
        float reach = 0.0f;
        for (const auto& mesh : parsed_meshes) {
            for (const auto& v : mesh.positions) {
                reach = std::max(reach, v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            }
        }
        reach = std::sqrt(reach);
        const u32 model_id = u32(result.models.size());
        auto& origins = result.models.emplace_back();
        for (const auto& origin : model.origins) {
            origins.push_back({{origin[0], origin[1], origin[2]}, reach * origin[3]});
        }
        for (u32 i = 0; i < parsed_meshes.size(); ++i) {
            const auto& mesh = parsed_meshes[i];
            // Every detail level, since the game draws a LOD from afar.
            for (u32 lod = 0; lod < mesh.face_indices.size(); ++lod) {
                const u32 count = mesh.face_indices[lod];
                if (count < MinIndices ||
                    (lod > 0 && (count < MinFarLodIndices ||
                                 count == mesh.face_indices[lod - 1]))) {
                    continue;
                }
                result.meshes[count].push_back({u32(mesh.positions.size()), name, i, lod,
                                                model.placements, model.event, model_id});
            }
        }
        ++animated;
        placements += model.placements;
        event_placements += model.event ? model.placements : 0;
        meshes += u32(parsed_meshes.size());
        listing += fmt::format(" {} x{}{}", name, model.placements, model.event ? " (events)" : "");
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    std::string map_list;
    for (const auto& map : maps) {
        map_list += " " + map;
    }
    std::printf("RT movable:%s: %u animated object models of %u read (%u placements, %u of them "
                "moved by events), %u meshes, in %lld ms:%s\n",
                map_list.c_str(), animated, binders, placements, event_placements, meshes,
                (long long)ms, listing.c_str());
    std::scoped_lock lock{mutex};
    parsed = std::move(result);
}

} // namespace Vulkan
