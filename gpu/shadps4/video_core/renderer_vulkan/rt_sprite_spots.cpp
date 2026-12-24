// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_sprite_spots.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <fmt/format.h>
#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/rt_map_files.h"
#include "video_core/renderer_vulkan/rt_movable_objects.h"

namespace Vulkan {

namespace {

using Point = RtSpriteSpots::Point;

/// Bytes read of a map piece's file: enough for its header, dummy points and bones.
constexpr size_t PieceHead = 32 * 1024;
/// Spots of one kind nearer than this are one (variants of a piece at the same place).
constexpr float SameSpot = 0.05f;
/// A saved verdict is a spot's within this (saved to the millimetre).
constexpr float SameVerdict = 0.02f;
constexpr size_t FiresMost = 256;
constexpr u32 SaveEvery = 600; ///< frames

float Distance(const Point& a, const Point& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

std::filesystem::path SavedPath() {
    const char* config = std::getenv("BB_CONFIG");
    const std::filesystem::path dir = config && config[0]
                                          ? std::filesystem::path(config).parent_path()
                                          : std::filesystem::path{};
    return dir / "rt_sprite_spots.txt";
}

/// The first `bytes` of a game file, as stored.
bool ReadHead(const std::string& guest, size_t bytes, std::vector<u8>& out) {
    char host[1024];
    if (runtime_file_translate(guest.c_str(), host, sizeof(host)) != 0) {
        return false;
    }
    std::ifstream file(host, std::ios::binary);
    if (!file) {
        return false;
    }
    out.resize(bytes);
    file.read(reinterpret_cast<char*>(out.data()), std::streamsize(bytes));
    out.resize(size_t(file.gcount()));
    return !out.empty();
}

/// A map piece's dummy points. Only the file's head is read and inflated.
bool PieceDummies(const std::string& map, const std::string& model,
                  std::vector<RtMapFiles::Dummy>& out) {
    // A map's variants by time of day (m24_01_00_01) share the pieces of its first
    // (m24_01_00_00).
    const std::string base = map.substr(0, 10) + "00";
    const std::string guest =
        "/app0/dvdroot_ps4/map/" + base + "/" + base + "_" + model.substr(1) + ".flver.dcx";
    std::vector<u8> raw, head;
    if (!ReadHead(guest, PieceHead, raw) || !RtMapFiles::InflateHead(raw, 0x80, head)) {
        return false;
    }
    const size_t need = RtMapFiles::FlverHeadSize(head);
    if (need == 0 || !RtMapFiles::InflateHead(raw, need, head)) {
        return false;
    }
    if (head.size() < need && !RtMovableObjects::ReadGameFile(guest, head)) {
        return false;
    }
    return RtMapFiles::ParseFlverDummies(head, out);
}

/// An object's dummy points: those of the intact model in its binder.
bool ObjectDummies(const std::string& model, std::vector<RtMapFiles::Dummy>& out) {
    std::vector<u8> archive, flver;
    std::vector<RtMapFiles::BinderFile> contents;
    if (!RtMovableObjects::ReadGameFile("/app0/dvdroot_ps4/obj/" + model + ".objbnd.dcx",
                                        archive) ||
        !RtMapFiles::ParseBinder(archive, contents)) {
        return false;
    }
    const auto main = std::ranges::find_if(contents, [&](const RtMapFiles::BinderFile& file) {
        return file.name == model + ".flver";
    });
    return main != contents.end() && RtMapFiles::Inflate(main->data, flver) &&
           RtMapFiles::ParseFlverDummies(flver, out);
}

} // namespace

RtSpriteSpots::RtSpriteSpots() {
    Load();
}

RtSpriteSpots::~RtSpriteSpots() {
    worker = {};
    if (unsaved) {
        Save();
    }
}

RtSpriteSpots::Read RtSpriteSpots::ReadMap(const std::string& name) {
    const auto start = std::chrono::steady_clock::now();
    Read result{.name = name};
    std::vector<u8> msb;
    std::vector<RtMapFiles::Part> parts;
    std::vector<RtMapFiles::Effect> effects;
    if (name.size() < 12 ||
        !RtMovableObjects::ReadGameFile("/app0/dvdroot_ps4/map/mapstudio/" + name + ".msb.dcx",
                                        msb) ||
        !RtMapFiles::ParseMsbParts(msb, parts) || !RtMapFiles::ParseMsbEffects(msb, effects)) {
        return result;
    }
    const auto add = [&](std::string kind, const Point& at) {
        for (const auto& [known, where] : result.spots) {
            if (Distance(where, at) < SameSpot && known == kind) {
                return;
            }
        }
        result.spots.emplace_back(std::move(kind), at);
    };
    const std::string area = name.substr(1, 2);
    std::map<std::string, std::vector<RtMapFiles::Dummy>> models;
    for (const RtMapFiles::Part& part : parts) {
        if (part.model.size() < 2) {
            continue;
        }
        const bool piece = part.kind == RtMapFiles::Part::Kind::MapPiece;
        const auto [model, fresh] = models.try_emplace(part.model);
        if (fresh) {
            ++result.models;
            if (!(piece ? PieceDummies(name, part.model, model->second)
                        : ObjectDummies(part.model, model->second))) {
                ++result.unread;
            }
        }
        for (const RtMapFiles::Dummy& dummy : model->second) {
            add(piece ? fmt::format("piece:{}:{}", area, dummy.reference)
                      : fmt::format("object:{}:{}", part.model, dummy.reference),
                RtMapFiles::ToWorld(part, dummy.position));
        }
    }
    for (const RtMapFiles::Effect& effect : effects) {
        add(fmt::format("event:{}", effect.id), effect.position);
    }
    result.milliseconds =
        std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start)
            .count();
    return result;
}

u32 RtSpriteSpots::KindOf(const std::string& kind) {
    const auto known = std::ranges::find(kinds, kind);
    if (known != kinds.end()) {
        return u32(known - kinds.begin());
    }
    kinds.push_back(kind);
    kind_spots.push_back(0);
    kind_verdicts.emplace_back();
    return u32(kinds.size() - 1);
}

s32 RtSpriteSpots::VerdictOf(u32 kind, const Point& at) const {
    for (const u32 index : kind_verdicts[kind]) {
        if (Distance(verdicts[index].at, at) < SameVerdict) {
            return s32(index);
        }
    }
    return -1;
}

void RtSpriteSpots::Judge(Spot& spot, bool dark) {
    if (spot.verdict < 0) {
        spot.verdict = s32(verdicts.size());
        kind_verdicts[spot.kind].push_back(u32(verdicts.size()));
        verdicts.push_back({spot.kind, spot.at, dark});
    } else {
        verdicts[spot.verdict].dark = dark;
    }
    unsaved = true;
}

void RtSpriteSpots::Pump() {
    char names[8][16];
    const u32 count = runtime_loaded_maps(names, 8);
    std::vector<std::string> loaded;
    for (u32 i = 0; i < count; ++i) {
        loaded.emplace_back(names[i], strnlen(names[i], sizeof(names[i])));
    }
    const auto is_loaded = [&](const std::string& name) {
        return std::ranges::find(loaded, name) != loaded.end();
    };
    bool changed = std::erase_if(maps, [&](const Map& map) { return !is_loaded(map.name); }) > 0;
    std::erase_if(pending, [&](const std::string& name) { return !is_loaded(name); });
    for (const std::string& name : loaded) {
        if (name != reading && std::ranges::find(pending, name) == pending.end() &&
            std::ranges::find(maps, name, &Map::name) == maps.end()) {
            pending.push_back(name);
        }
    }
    std::optional<Read> ready;
    {
        std::scoped_lock lock{mutex};
        ready = std::exchange(read, std::nullopt);
    }
    if (ready) {
        reading.clear();
        std::printf("RT sprite spots: %s: %zu spots where the map's files hang effects (%u "
                    "models, %u not read), %.0f ms\n",
                    ready->name.c_str(), ready->spots.size(), ready->models, ready->unread,
                    ready->milliseconds);
        if (is_loaded(ready->name)) {
            Map& map = maps.emplace_back();
            map.name = ready->name;
            for (const auto& [kind, at] : ready->spots) {
                Spot& spot = map.spots.emplace_back(Spot{at, KindOf(kind)});
                spot.verdict = VerdictOf(spot.kind, at);
                if (spot.verdict >= 0) {
                    const bool dark = verdicts[spot.verdict].dark;
                    spot.seen = !dark;
                    spot.dark = dark && rules.keep_dark;
                }
            }
            changed = true;
        }
    }
    if (reading.empty() && !pending.empty()) {
        reading = pending.front();
        pending.erase(pending.begin());
        worker = std::jthread([this, name = reading](std::stop_token) {
            Read result = ReadMap(name);
            std::scoped_lock lock{mutex};
            read = std::move(result);
        });
    }
    if (changed) {
        ++version;
        std::ranges::fill(kind_spots, 0u);
        for (const Map& map : maps) {
            for (const Spot& spot : map.spots) {
                ++kind_spots[spot.kind];
            }
        }
    }
}

bool RtSpriteSpots::Near(const Point& at, float within) const {
    for (const Map& map : maps) {
        for (const Spot& spot : map.spots) {
            if (std::hypot(at[0] - spot.at[0], at[1] - spot.at[1], at[2] - spot.at[2]) < within) {
                return true;
            }
        }
    }
    return false;
}

RtSpriteSpots::Fire* RtSpriteSpots::FireOf(u32 kind, u64 texture) {
    for (Fire& fire : fires) {
        if (fire.kind == kind && fire.texture.key == texture) {
            return &fire;
        }
    }
    return nullptr;
}

bool RtSpriteSpots::Trusted(const Fire& fire) const {
    const bool proven = fire.seen >= Proven || (fire.seen >= 1 && kind_spots[fire.kind] == 1);
    return proven && (rules.strict
                          ? float(fire.dark) <= DarkShare * float(fire.seen + fire.dark)
                          : fire.dark <= fire.seen);
}

RtSpriteSpots::Spot* RtSpriteSpots::SpotOf(const Point& at, float width) {
    const float across_most = AcrossBase + AcrossShare * width;
    Spot* nearest = nullptr;
    float nearest_off = 0.0f;
    for (Map& map : maps) {
        for (Spot& spot : map.spots) {
            const float rise = at[1] - spot.at[1];
            const float across = std::hypot(at[0] - spot.at[0], at[2] - spot.at[2]);
            if (rise < RiseLow || rise > RiseHigh || across > across_most) {
                continue;
            }
            const float off = std::hypot(across, rise);
            if (!nearest || off < nearest_off) {
                nearest = &spot;
                nearest_off = off;
            }
        }
    }
    return nearest;
}

void RtSpriteSpots::Learn(RtSpriteLights::Source& source) {
    source.learned = true;
    Spot* const spot = SpotOf(source.at, source.width);
    if (!spot) {
        return;
    }
    Fire* fire = FireOf(spot->kind, source.texture.key);
    if (!fire) {
        if (source.placed || fires.size() >= FiresMost) {
            return;
        }
        fire = &fires.emplace_back();
        fire->kind = spot->kind;
        fire->texture = source.texture;
        std::printf("RT sprite spots: %s carries texture %016llx: a fire at (%.2f %.2f %.2f), "
                    "%.2f m over its spot; %u spots of the kind in the loaded maps\n",
                    kinds[spot->kind].c_str(),
                    static_cast<unsigned long long>(source.texture.key), source.at[0],
                    source.at[1], source.at[2], source.at[1] - spot->at[1],
                    kind_spots[spot->kind]);
    }
    // A fire that started from its sprites adds its measures to the kind's averages.
    if (!source.placed && fire->measured < Averaged) {
        const float share = 1.0f / float(++fire->measured);
        const auto mix = [share](float& average, float value) {
            average += (value - average) * share;
        };
        mix(fire->rise, source.at[1] - spot->at[1]);
        mix(fire->width, source.width);
        mix(fire->height, source.height);
        mix(fire->size, source.size);
        mix(fire->area, source.area_avg);
        mix(fire->glow, source.glow_avg);
        unsaved = true;
    }
    spot->dark = false;
    if (spot->verdict < 0 || verdicts[spot->verdict].dark) {
        Judge(*spot, false);
    }
    if (!spot->seen) {
        spot->seen = true;
        const bool trusted = Trusted(*fire);
        ++fire->seen;
        ++counts.confirmed;
        unsaved = true;
        if (!trusted && Trusted(*fire)) {
            std::printf("RT sprite spots: %s trusted for texture %016llx: fires drawn at %u of "
                        "its %u spots; the others are lit ahead of their sprites\n",
                        kinds[fire->kind].c_str(),
                        static_cast<unsigned long long>(fire->texture.key), fire->seen,
                        kind_spots[fire->kind]);
        }
    }
}

void RtSpriteSpots::Update(RtSpriteLights& lights, const Point& camera,
                           const std::function<bool(u64, const Point&)>& marked,
                           const Rules& given) {
    ++frame;
    // When the rules change, the placed fires start over under the new ones.
    if (given != rules) {
        rules = given;
        for (Map& map : maps) {
            for (Spot& spot : map.spots) {
                if (spot.verdict >= 0 && verdicts[spot.verdict].dark) {
                    spot.dark = rules.keep_dark;
                }
            }
        }
        lights.DropPlaced();
    }
    // A source put out: its spot is dark. One never drawn there counts against the kind,
    // once (its verdict is kept).
    for (const RtSpriteLights::PutOut& out : lights.TakePutOut()) {
        Spot* nearest = nullptr;
        Fire* nearest_fire = nullptr;
        float nearest_off = RtSpriteLights::Join;
        for (Map& map : maps) {
            for (Spot& spot : map.spots) {
                Fire* const fire = FireOf(spot.kind, out.key);
                if (!fire) {
                    continue;
                }
                const Point stands{spot.at[0], spot.at[1] + fire->rise, spot.at[2]};
                if (const float off = Distance(stands, out.at); off < nearest_off) {
                    nearest = &spot;
                    nearest_fire = fire;
                    nearest_off = off;
                }
            }
        }
        if (nearest && !nearest->dark) {
            nearest->dark = true;
            ++counts.dark;
            const bool known = nearest->verdict >= 0 && verdicts[nearest->verdict].dark;
            if (!out.seen && !known) {
                if (!nearest->seen) {
                    ++nearest_fire->dark;
                }
                Judge(*nearest, true);
            }
        }
    }
    if (maps.empty()) {
        return;
    }
    for (RtSpriteLights::Source& source : lights.Sources()) {
        if (!source.learned && source.drawn && source.measured && source.steady &&
            !source.moving) {
            Learn(source);
        }
    }
    if (frame % PlaceEvery == 0 && !fires.empty()) {
        struct Candidate {
            float distance;
            Point at;
            const Fire* fire;
        };
        std::vector<Candidate> candidates;
        for (const Map& map : maps) {
            for (const Spot& spot : map.spots) {
                const float distance = Distance(camera, spot.at);
                if (spot.dark || distance > PlaceNear) {
                    continue;
                }
                for (const Fire& fire : fires) {
                    if (fire.kind != spot.kind || !Trusted(fire)) {
                        continue;
                    }
                    const Point at{spot.at[0], spot.at[1] + fire.rise, spot.at[2]};
                    if (marked(fire.texture.key, at)) {
                        candidates.push_back({distance, at, &fire});
                    }
                }
            }
        }
        std::ranges::sort(candidates, {}, &Candidate::distance);
        if (candidates.size() > PlacedMost) {
            // The placed fires beyond the nearest spots give way (a fire stands up to
            // RiseHigh over its spot).
            lights.DropPlaced(camera, candidates[PlacedMost].distance + RiseHigh);
            candidates.resize(PlacedMost);
        }
        for (const Candidate& c : candidates) {
            counts.placed += lights.Place(c.fire->texture, c.at, c.fire->width, c.fire->height,
                                          c.fire->size, c.fire->area, c.fire->glow);
        }
    }
    if (unsaved && frame - saved_frame >= SaveEvery) {
        Save();
    }
}

RtSpriteSpots::Counts RtSpriteSpots::TakeCounts() {
    Counts taken = std::exchange(counts, {});
    taken.maps = u32(maps.size());
    for (const Map& map : maps) {
        taken.spots += u32(map.spots.size());
        for (const Spot& spot : map.spots) {
            taken.kept_dark +=
                rules.keep_dark && spot.verdict >= 0 && verdicts[spot.verdict].dark;
        }
    }
    taken.fires = u32(fires.size());
    for (const Fire& fire : fires) {
        taken.trusted += Trusted(fire);
    }
    return taken;
}

void RtSpriteSpots::Load() {
    FILE* file = std::fopen(SavedPath().string().c_str(), "r");
    if (!file) {
        return;
    }
    char line[512];
    while (std::fgets(line, sizeof(line), file)) {
        char kind[96];
        char verdict[8];
        Point at{};
        if (std::sscanf(line, "spot %95s %f %f %f %7s", kind, &at[0], &at[1], &at[2],
                        verdict) == 5) {
            const u32 index = KindOf(kind);
            kind_verdicts[index].push_back(u32(verdicts.size()));
            verdicts.push_back({index, at, std::strcmp(verdict, "dark") == 0});
            continue;
        }
        unsigned long long key = 0;
        Fire fire;
        if (std::sscanf(line,
                        "%95s %llx %u %u rise %f width %f height %f size %f area %f glow %f "
                        "seen %u dark %u",
                        kind, &key, &fire.texture.width, &fire.texture.height, &fire.rise,
                        &fire.width, &fire.height, &fire.size, &fire.area, &fire.glow,
                        &fire.seen, &fire.dark) == 12 &&
            kind[0] != '#' && fires.size() < FiresMost) {
            fire.kind = KindOf(kind);
            fire.texture.key = key;
            fire.measured = Averaged;
            fires.push_back(fire);
        }
    }
    std::fclose(file);
}

void RtSpriteSpots::Save() {
    unsaved = false;
    saved_frame = frame;
    FILE* file = std::fopen(SavedPath().string().c_str(), "w");
    if (!file) {
        return;
    }
    std::fprintf(file,
                 "# bbport: which of the game's effect spots carry a light source texture "
                 "(rt_sprite_marks.txt),\n# learned from the fires drawn. Written by the game; "
                 "safe to delete.\n# <kind> <texture> <width> <height> rise <m> width <m> "
                 "height <m> size <m> area <m2> glow <x>\n#        seen <spots> dark <spots>\n"
                 "# spot <kind> <x> <y> <z> lit|dark: what a spot turned out to be (a dark one "
                 "is not lit ahead again)\n");
    for (const Fire& fire : fires) {
        std::fprintf(file,
                     "%s %016llx %u %u rise %.3f width %.3f height %.3f size %.3f area %.4f "
                     "glow %.4f seen %u dark %u\n",
                     kinds[fire.kind].c_str(), static_cast<unsigned long long>(fire.texture.key),
                     fire.texture.width, fire.texture.height, fire.rise, fire.width, fire.height,
                     fire.size, fire.area, fire.glow, fire.seen, fire.dark);
    }
    for (const Verdict& verdict : verdicts) {
        std::fprintf(file, "spot %s %.3f %.3f %.3f %s\n", kinds[verdict.kind].c_str(),
                     verdict.at[0], verdict.at[1], verdict.at[2], verdict.dark ? "dark" : "lit");
    }
    std::fclose(file);
}

} // namespace Vulkan
