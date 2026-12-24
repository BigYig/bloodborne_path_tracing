// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_sprite_marks.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>

#include "bbport_settings.h"
#include "video_core/renderer_vulkan/rt_area_settings.h"

namespace Vulkan {

namespace {

std::filesystem::path MarksPath() {
    return RtAreaSettings::SettingsDirectory() / "rt_sprite_marks.txt";
}

unsigned long long Hex(u64 key) {
    return static_cast<unsigned long long>(key);
}

bool Holds(const std::vector<RtSpriteMarks::Entry>& list, u64 key) {
    return std::ranges::any_of(list, [key](const auto& e) { return e.key == key; });
}

const char* Name(RtSpriteMarks::Kind kind) {
    switch (kind) {
    case RtSpriteMarks::Kind::Mist:
        return "mist";
    case RtSpriteMarks::Kind::Hint:
        return "mist hint";
    case RtSpriteMarks::Kind::Lit:
        return "lit";
    case RtSpriteMarks::Kind::Kept:
        return "kept as the game draws it";
    default:
        return "relit";
    }
}

} // namespace

RtSpriteMarks::RtSpriteMarks() {
    Load();
    Publish();
}

RtSpriteMarks::Kind RtSpriteMarks::KindOf(u64 key) const noexcept {
    return Holds(mists, key)    ? Kind::Mist
           : Holds(relits, key) ? Kind::Relit
           : Holds(hints, key)  ? Kind::Hint
           : Holds(lits, key)   ? Kind::Lit
           : Holds(kepts, key)  ? Kind::Kept
                                : Kind::None;
}

int RtSpriteMarks::MistSlot(u64 key) const noexcept {
    const auto found = std::ranges::find(mists, key, &Entry::key);
    return found == mists.end() ? -1 : int(found - mists.begin());
}

bool RtSpriteMarks::Remove(u64 key) {
    const auto is_key = [key](const Entry& e) { return e.key == key; };
    return std::erase_if(mists, is_key) + std::erase_if(relits, is_key) +
               std::erase_if(hints, is_key) + std::erase_if(lits, is_key) +
               std::erase_if(kepts, is_key) !=
           0;
}

void RtSpriteMarks::Mark(Kind kind, u64 key, u32 width, u32 height) {
    // Unmarking a texture that only has light source marks removes those.
    if (key == 0 || (KindOf(key) == kind && !LightTexture(key))) {
        return;
    }
    if (kind != Kind::None && List(kind).size() >= MostOf(kind)) {
        std::printf("RT sprites: texture %016llx not marked %s: %u is the most (unmark one)\n",
                    Hex(key), Name(kind), MostOf(kind));
        return;
    }
    Remove(key);
    // A texture has either a kind or light source marks.
    if (const size_t gone = std::erase_if(lights, [key](const Light& l) { return l.key == key; })) {
        std::printf("RT sprites: texture %016llx: its %zu light source mark%s taken away\n",
                    Hex(key), gone, gone == 1 ? "" : "s");
    }
    if (kind == Kind::None) {
        std::printf("RT sprites: texture %016llx unmarked", Hex(key));
    } else {
        List(kind).push_back({key, width, height});
        std::printf("RT sprites: texture %016llx (%u x %u) marked %s", Hex(key), width, height,
                    Name(kind));
    }
    std::printf(" (%zu mist, %zu relit, %zu mist hint, %zu lit, %zu kept)\n", mists.size(),
                relits.size(), hints.size(), lits.size(), kepts.size());
    Save();
    Publish();
}

bool RtSpriteMarks::Bursts(u64 key) const noexcept {
    return Holds(bursts, key);
}

void RtSpriteMarks::MarkBursts(u64 key, bool on, u32 width, u32 height) {
    if (key == 0 || Bursts(key) == on) {
        return;
    }
    if (on && bursts.size() >= Most) {
        std::printf("RT sprites: texture %016llx's bursts not marked: %u is the most (unmark "
                    "one)\n",
                    Hex(key), Most);
        return;
    }
    if (on) {
        bursts.push_back({key, width, height});
    } else {
        std::erase_if(bursts, [key](const Entry& e) { return e.key == key; });
    }
    std::printf("RT sprites: texture %016llx: its bursts %s (%zu textures' do)\n", Hex(key),
                on ? "punch the fog" : "no longer punch the fog", bursts.size());
    Save();
    Publish();
}

bool RtSpriteMarks::Hidden(u64 key) const noexcept {
    return Holds(hidden, key);
}

void RtSpriteMarks::MarkHidden(u64 key, bool on, u32 width, u32 height) {
    if (key == 0 || Hidden(key) == on) {
        return;
    }
    if (on && hidden.size() >= MostPlain) {
        std::printf("RT sprites: cannot hide texture %016llx: limit of %u hidden textures\n",
                    Hex(key), MostPlain);
        return;
    }
    if (on) {
        hidden.push_back({key, width, height});
    } else {
        std::erase_if(hidden, [key](const Entry& e) { return e.key == key; });
    }
    Save();
    Publish();
}

void RtSpriteMarks::Adopt(u64 old_key, u64 key) {
    if (old_key == 0 || key == 0 || old_key == key) {
        return;
    }
    u32 moved = 0;
    for (std::vector<Entry>* list : {&mists, &relits, &hints, &lits, &kepts, &bursts, &hidden}) {
        const auto old = std::ranges::find(*list, old_key, &Entry::key);
        if (old == list->end()) {
            continue;
        }
        ++moved;
        if (Holds(*list, key)) {
            list->erase(old); // the new key already has this mark
        } else {
            old->key = key; // in place, so a mist mark keeps its slot
        }
    }
    // A texture has one kind. If the two keys had different kinds, keep the first of mist,
    // relit, mist hint, lit, kept.
    if (moved != 0) {
        u32 kinds = 0;
        for (std::vector<Entry>* list : {&mists, &relits, &hints, &lits, &kepts}) {
            if (Holds(*list, key) && kinds++ != 0) {
                std::erase_if(*list, [key](const Entry& e) { return e.key == key; });
            }
        }
    }
    const bool everywhere = LightEverywhere(key) != nullptr;
    for (auto light = lights.begin(); light != lights.end();) {
        if (light->key != old_key) {
            ++light;
            continue;
        }
        ++moved;
        // Only one texture-wide mark; every place mark carries over.
        if (!light->place && everywhere) {
            light = lights.erase(light);
        } else {
            light->key = key;
            ++light;
        }
    }
    if (moved == 0) {
        return;
    }
    // A kind excludes light source marks.
    if (KindOf(key) != Kind::None) {
        std::erase_if(lights, [key](const Light& l) { return l.key == key; });
    }
    std::printf("RT sprites: texture %016llx goes by its own image's fingerprint %016llx now: "
                "%u mark%s of it re-keyed\n",
                Hex(old_key), Hex(key), moved, moved == 1 ? "" : "s");
    Save();
    Publish();
}

bool RtSpriteMarks::LightTexture(u64 key) const noexcept {
    return std::ranges::any_of(lights, [key](const Light& l) { return l.key == key; });
}

const RtSpriteMarks::Light* RtSpriteMarks::LightEverywhere(u64 key) const noexcept {
    const auto found = std::ranges::find_if(
        lights, [key](const Light& l) { return l.key == key && !l.place; });
    return found == lights.end() ? nullptr : &*found;
}

u32 RtSpriteMarks::LightPlaces(u64 key) const noexcept {
    return u32(std::ranges::count_if(lights,
                                     [key](const Light& l) { return l.key == key && l.place; }));
}

const RtSpriteMarks::Light* RtSpriteMarks::LightFor(u64 key, u32 area,
                                                    const std::array<float, 3>& at) const noexcept {
    const Light* everywhere = nullptr;
    const Light* nearest = nullptr;
    float nearest_d2 = 0.0f;
    for (const Light& l : lights) {
        if (l.key != key) {
            continue;
        }
        if (!l.place) {
            everywhere = &l;
            continue;
        }
        if (l.area != area) {
            continue;
        }
        const float dx = l.at[0] - at[0], dy = l.at[1] - at[1], dz = l.at[2] - at[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 < l.within * l.within && (!nearest || d2 < nearest_d2)) {
            nearest = &l;
            nearest_d2 = d2;
        }
    }
    return nearest ? nearest : everywhere;
}

u32 RtSpriteMarks::MarkLight(Light mark) {
    if (mark.key == 0 || (mark.place && mark.area == 0)) {
        return 0;
    }
    mark.intensity = std::clamp(mark.intensity, 0.0f, MaxIntensity);
    mark.reach = std::clamp(mark.reach, 0.5f, MaxReach);
    mark.within = std::clamp(mark.within, 0.25f, 8.0f);
    mark.size = std::isfinite(mark.size) ? std::clamp(mark.size, 0.0f, MaxSize) : 0.0f;
    // The mark this one replaces: the texture-wide mark, or the place mark at this spot.
    Light* old = nullptr;
    for (Light& l : lights) {
        if (l.key != mark.key || l.place != mark.place) {
            continue;
        }
        if (!mark.place) {
            old = &l;
            break;
        }
        const float dx = l.at[0] - mark.at[0], dy = l.at[1] - mark.at[1],
                    dz = l.at[2] - mark.at[2];
        if (l.area == mark.area && dx * dx + dy * dy + dz * dz < l.within * l.within) {
            old = &l;
            break;
        }
    }
    if (!old && lights.size() >= MostLights) {
        std::printf("RT sprites: texture %016llx not marked a light source: %u is the most "
                    "(remove one)\n",
                    Hex(mark.key), MostLights);
        return 0;
    }
    // A texture has either a kind or light source marks.
    if (Remove(mark.key)) {
        std::printf("RT sprites: texture %016llx: its other mark taken away\n", Hex(mark.key));
    }
    mark.id = old ? old->id : next_light_id++;
    if (old) {
        *old = mark;
    } else {
        lights.push_back(mark);
    }
    if (mark.place) {
        std::printf("RT sprites: texture %016llx (%u x %u) marked a light source at (%.2f %.2f "
                    "%.2f) in area %u, within %.2f m",
                    Hex(mark.key), mark.width, mark.height, mark.at[0], mark.at[1], mark.at[2],
                    mark.area, mark.within);
    } else {
        std::printf("RT sprites: texture %016llx (%u x %u) marked a light source, every sprite "
                    "of it",
                    Hex(mark.key), mark.width, mark.height);
    }
    std::printf(": intensity %.2f, reach %.1f m, colour %.2f %.2f %.2f, for a fire of %.2f m "
                "(%zu light source marks)\n",
                mark.intensity, mark.reach, mark.colour[0], mark.colour[1], mark.colour[2],
                mark.size, lights.size());
    Save();
    Publish();
    return mark.id;
}

void RtSpriteMarks::RemoveLight(u32 id) {
    const auto found = std::ranges::find(lights, id, &Light::id);
    if (found == lights.end()) {
        return;
    }
    std::printf("RT sprites: texture %016llx: its light source mark%s taken away\n",
                Hex(found->key), found->place ? " at a place" : "");
    lights.erase(found);
    Save();
    Publish();
}

void RtSpriteMarks::SetLight(u32 id, float intensity, float reach,
                             const std::array<float, 3>& colour, float size, bool save) {
    const auto found = std::ranges::find(lights, id, &Light::id);
    if (found == lights.end()) {
        return;
    }
    found->intensity = std::clamp(intensity, 0.0f, MaxIntensity);
    found->reach = std::clamp(reach, 0.5f, MaxReach);
    for (size_t c = 0; c < 3; ++c) {
        found->colour[c] = std::clamp(colour[c], 0.0f, 1.0f);
    }
    found->size = std::isfinite(size) ? std::clamp(size, 0.0f, MaxSize) : 0.0f;
    if (save) {
        std::printf("RT sprites: texture %016llx's light source: intensity %.2f, reach %.1f m, "
                    "colour %.2f %.2f %.2f, for a fire of %.2f m saved\n",
                    Hex(found->key), found->intensity, found->reach, found->colour[0],
                    found->colour[1], found->colour[2], found->size);
        Save();
    }
    Publish();
}

void RtSpriteMarks::SetAmount(u64 key, float amount, bool save) {
    const int slot = MistSlot(key);
    if (slot < 0) {
        return;
    }
    Entry& mark = mists[size_t(slot)];
    mark.amount = std::clamp(amount, 0.0f, MaxAmount);
    if (save) {
        std::printf("RT sprites: texture %016llx's fog amount %.2f saved\n", Hex(key), mark.amount);
        Save();
    }
    Publish();
}

void RtSpriteMarks::Publish() const {
    auto& s = BbSettings::Get();
    const auto dims = [](const Entry& e) {
        return int(std::min<u32>(e.width, 0xFFFF) << 16 | std::min<u32>(e.height, 0xFFFF));
    };
    for (u32 i = 0; i < std::min<u32>(u32(mists.size()), Most); ++i) {
        s.rt_sprite_mist_key[i] = mists[i].key;
        s.rt_sprite_mist_dims[i] = dims(mists[i]);
        s.rt_sprite_mist_amount[i] = mists[i].amount;
    }
    s.rt_sprite_mist_count = int(mists.size());
    for (u32 i = 0; i < std::min<u32>(u32(relits.size()), Most); ++i) {
        s.rt_sprite_relit_key[i] = relits[i].key;
        s.rt_sprite_relit_dims[i] = dims(relits[i]);
    }
    s.rt_sprite_relit_count = int(relits.size());
    for (u32 i = 0; i < std::min<u32>(u32(hints.size()), Most); ++i) {
        s.rt_sprite_hint_key[i] = hints[i].key;
        s.rt_sprite_hint_dims[i] = dims(hints[i]);
    }
    s.rt_sprite_hint_count = int(hints.size());
    static_assert(MostPlain == u32(BbSettings::SpritePlainMost));
    for (u32 i = 0; i < std::min<u32>(u32(lits.size()), MostPlain); ++i) {
        s.rt_sprite_lit_key[i] = lits[i].key;
        s.rt_sprite_lit_dims[i] = dims(lits[i]);
    }
    s.rt_sprite_lit_count = int(lits.size());
    for (u32 i = 0; i < std::min<u32>(u32(kepts.size()), MostPlain); ++i) {
        s.rt_sprite_kept_key[i] = kepts[i].key;
        s.rt_sprite_kept_dims[i] = dims(kepts[i]);
    }
    s.rt_sprite_kept_count = int(kepts.size());
    for (u32 i = 0; i < std::min<u32>(u32(bursts.size()), Most); ++i) {
        s.rt_sprite_burst_key[i] = bursts[i].key;
        s.rt_sprite_burst_dims[i] = dims(bursts[i]);
    }
    s.rt_sprite_burst_count = int(bursts.size());
    for (u32 i = 0; i < std::min<u32>(u32(hidden.size()), MostPlain); ++i) {
        s.rt_sprite_hidden_key[i] = hidden[i].key;
        s.rt_sprite_hidden_dims[i] = dims(hidden[i]);
    }
    s.rt_sprite_hidden_count = int(hidden.size());
    static_assert(MostLights == u32(BbSettings::SpriteLightsMost));
    for (u32 i = 0; i < std::min<u32>(u32(lights.size()), MostLights); ++i) {
        const Light& l = lights[i];
        s.rt_sprite_light_id[i] = int(l.id);
        s.rt_sprite_light_key[i] = l.key;
        s.rt_sprite_light_dims[i] =
            int(std::min<u32>(l.width, 0xFFFF) << 16 | std::min<u32>(l.height, 0xFFFF));
        s.rt_sprite_light_place[i] = l.place ? 1 : 0;
        s.rt_sprite_light_area[i] = int(l.area);
        s.rt_sprite_light_intensity[i] = l.intensity;
        s.rt_sprite_light_reach[i] = l.reach;
        s.rt_sprite_light_size[i] = l.size;
        for (u32 c = 0; c < 3; ++c) {
            s.rt_sprite_light_at[i][c] = l.at[c];
            s.rt_sprite_light_colour[i][c] = l.colour[c];
        }
    }
    s.rt_sprite_light_count = int(lights.size());
}

void RtSpriteMarks::Load() {
    const auto path = MarksPath();
    FILE* file = std::fopen(path.string().c_str(), "r");
    if (!file) {
        return;
    }
    // Older files may hold `glow-texture` lines. Such a sprite counts as unmarked, and the
    // line is dropped.
    char line[256];
    while (std::fgets(line, sizeof(line), file)) {
        unsigned long long key = 0;
        unsigned width = 0, height = 0;
        Kind kind = Kind::None;
        if (std::sscanf(line, "hidden-texture %llx %u %u", &key, &width, &height) == 3) {
            if (key != 0 && !Hidden(key) && hidden.size() < MostPlain) {
                hidden.push_back({key, width, height});
            }
            continue;
        }
        if (std::sscanf(line, "burst-texture %llx %u %u", &key, &width, &height) == 3) {
            // Independent of the kinds: a texture may have one of those too.
            if (key != 0 && !Bursts(key) && bursts.size() < Most) {
                bursts.push_back({key, width, height});
            }
            continue;
        }
        if (std::strncmp(line, "light-texture ", 14) == 0 ||
            std::strncmp(line, "light-place ", 12) == 0) {
            Light light;
            light.place = line[6] == 'p';
            if (std::sscanf(std::strchr(line, ' '), " %llx %u %u", &key, &width, &height) != 3 ||
                key == 0 || lights.size() >= MostLights || KindOf(key) != Kind::None) {
                continue;
            }
            light.key = key;
            light.width = width;
            light.height = height;
            if (const char* area = std::strstr(line, " area ")) {
                std::sscanf(area, " area %u", &light.area);
            }
            if (const char* at = std::strstr(line, " at ")) {
                std::sscanf(at, " at %f %f %f", &light.at[0], &light.at[1], &light.at[2]);
            }
            if (const char* within = std::strstr(line, " within ")) {
                std::sscanf(within, " within %f", &light.within);
            }
            if (const char* intensity = std::strstr(line, " intensity ")) {
                std::sscanf(intensity, " intensity %f", &light.intensity);
            }
            if (const char* reach = std::strstr(line, " reach ")) {
                std::sscanf(reach, " reach %f", &light.reach);
            }
            if (const char* colour = std::strstr(line, " colour ")) {
                std::sscanf(colour, " colour %f %f %f", &light.colour[0], &light.colour[1],
                            &light.colour[2]);
            }
            if (const char* size = std::strstr(line, " size ")) {
                std::sscanf(size, " size %f", &light.size);
            }
            light.size = std::isfinite(light.size) ? std::clamp(light.size, 0.0f, MaxSize) : 0.0f;
            // A place mark needs an area; a texture has one texture-wide mark.
            if ((light.place && light.area == 0) || (!light.place && LightEverywhere(key))) {
                continue;
            }
            light.intensity = std::clamp(light.intensity, 0.0f, MaxIntensity);
            light.reach = std::clamp(light.reach, 0.5f, MaxReach);
            light.within = std::clamp(light.within, 0.25f, 8.0f);
            for (float& c : light.colour) {
                c = std::clamp(c, 0.0f, 1.0f);
            }
            light.id = next_light_id++;
            lights.push_back(light);
            continue;
        }
        if (std::sscanf(line, "mist-texture %llx %u %u", &key, &width, &height) == 3) {
            kind = Kind::Mist;
        } else if (std::sscanf(line, "lit-texture %llx %u %u", &key, &width, &height) == 3) {
            kind = Kind::Relit;
        } else if (std::sscanf(line, "hint-texture %llx %u %u", &key, &width, &height) == 3) {
            kind = Kind::Hint;
        } else if (std::sscanf(line, "lit-only-texture %llx %u %u", &key, &width, &height) == 3) {
            kind = Kind::Lit;
        } else if (std::sscanf(line, "kept-texture %llx %u %u", &key, &width, &height) == 3) {
            kind = Kind::Kept;
        }
        if (kind == Kind::None || key == 0 || KindOf(key) != Kind::None || LightTexture(key) ||
            List(kind).size() >= MostOf(kind)) {
            continue;
        }
        Entry entry{key, width, height};
        if (const char* amount = std::strstr(line, " amount ")) {
            if (std::sscanf(amount, " amount %f", &entry.amount) != 1) {
                entry.amount = DefaultAmount;
            }
            entry.amount = std::clamp(entry.amount, 0.0f, MaxAmount);
        }
        List(kind).push_back(entry);
    }
    std::fclose(file);
    if (!mists.empty() || !relits.empty() || !hints.empty() || !lits.empty() ||
        !kepts.empty() || !bursts.empty() || !lights.empty()) {
        std::printf("RT sprites: %zu mist, %zu relit, %zu mist hint, %zu lit and %zu kept "
                    "texture marks, %zu textures whose bursts punch the fog and %zu light "
                    "source marks, read from %s\n",
                    mists.size(), relits.size(), hints.size(), lits.size(), kepts.size(),
                    bursts.size(), lights.size(), path.string().c_str());
    }
}

void RtSpriteMarks::Save() const {
    const auto path = MarksPath();
    FILE* file = std::fopen(path.string().c_str(), "w");
    if (!file) {
        std::printf("RT sprites: cannot write %s\n", path.string().c_str());
        return;
    }
    std::fprintf(file,
                 "# bbport: sprite and additive overlay marks. Each line identifies a texture\n"
                 "# by a fingerprint of its contents and gives its size. A sprite\n"
                 "# texture without a line takes the light around it where it covers what is\n"
                 "# behind it (the menu's Light unmarked smoke, dust and splashes), and stays\n"
                 "# exactly as the game draws it otherwise.\n"
                 "#\n"
                 "# Mist: the fog stands in for every sprite drawn with the texture - fog forms\n"
                 "# where it floats and the sprite is left out - by this much of a fragment's\n"
                 "# alpha (the sheets are drawn thin, so it runs above 1; 0-%g):\n"
                 "# mist-texture <fingerprint hex> <width> <height> amount <x>\n"
                 "#\n"
                 "# Relit smoke: drawn as the game draws it, in its own shape, but lit by the\n"
                 "# path-traced light around it (the fog's light where the fog reaches):\n"
                 "# lit-texture <fingerprint hex> <width> <height>\n"
                 "#\n"
                 "# Lit: the same light on the sprite and nothing else, no fog (the smoke of a\n"
                 "# hit, a splash):\n"
                 "# lit-only-texture <fingerprint hex> <width> <height>\n"
                 "#\n"
                 "# Kept: always exactly as the game draws it:\n"
                 "# kept-texture <fingerprint hex> <width> <height>\n"
                 "#\n"
                 "# Mist hint: where it floats tells the fog the height mist belongs at there;\n"
                 "# left out while that mist runs (Marked mist hint in the menu):\n"
                 "# hint-texture <fingerprint hex> <width> <height>\n"
                 "#\n"
                 "# Bursts punch the fog: where sprites of the texture appear and are gone again\n"
                 "# within seconds (the dust a heavy attack throws up), the fog is blown away.\n"
                 "# Apart from the kinds above: a texture may have one of those lines too.\n"
                 "# burst-texture <fingerprint hex> <width> <height>\n"
                 "#\n"
                 "# Hidden during path tracing, independently of other sprite marks:\n"
                 "# hidden-texture <fingerprint hex> <width> <height>\n"
                 "#\n"
                 "# Light source: the texture's sprites shine (flames, embers, a lamp's glow),\n"
                 "# drawn as the game draws them. Every sprite of the texture, or only the ones\n"
                 "# within some metres of a spot of one area (the game's map number); such a\n"
                 "# place's line takes over from the texture's own there. Intensity 1 is one of\n"
                 "# the game's candle lamps, reach in metres, the colour's strongest channel 1.\n"
                 "# Size: how large a fire (metres across) that intensity and reach are for - a\n"
                 "# larger fire of the texture shines brighter and farther, a smaller one less;\n"
                 "# 0: every fire the same.\n"
                 "# A texture has these or one of the kinds above, not both.\n"
                 "# light-texture <fingerprint hex> <width> <height> intensity <x> reach <m>\n"
                 "#               colour <r> <g> <b> size <m>\n"
                 "# light-place <fingerprint hex> <width> <height> area <map> at <x> <y> <z>\n"
                 "#             within <m> intensity <x> reach <m> colour <r> <g> <b> size <m>\n",
                 MaxAmount);
    if (!mists.empty()) {
        std::fprintf(file, "\n");
    }
    for (const auto& e : mists) {
        std::fprintf(file, "mist-texture %016llx %u %u amount %.3f\n", Hex(e.key), e.width,
                     e.height, e.amount);
    }
    if (!relits.empty()) {
        std::fprintf(file, "\n");
    }
    for (const auto& e : relits) {
        std::fprintf(file, "lit-texture %016llx %u %u\n", Hex(e.key), e.width, e.height);
    }
    if (!hints.empty()) {
        std::fprintf(file, "\n");
    }
    for (const auto& e : hints) {
        std::fprintf(file, "hint-texture %016llx %u %u\n", Hex(e.key), e.width, e.height);
    }
    if (!lits.empty()) {
        std::fprintf(file, "\n");
    }
    for (const auto& e : lits) {
        std::fprintf(file, "lit-only-texture %016llx %u %u\n", Hex(e.key), e.width, e.height);
    }
    if (!kepts.empty()) {
        std::fprintf(file, "\n");
    }
    for (const auto& e : kepts) {
        std::fprintf(file, "kept-texture %016llx %u %u\n", Hex(e.key), e.width, e.height);
    }
    if (!bursts.empty()) {
        std::fprintf(file, "\n");
    }
    for (const auto& e : bursts) {
        std::fprintf(file, "burst-texture %016llx %u %u\n", Hex(e.key), e.width, e.height);
    }
    if (!hidden.empty()) {
        std::fprintf(file, "\n");
    }
    for (const Entry& e : hidden) {
        std::fprintf(file, "hidden-texture %016llx %u %u\n", Hex(e.key), e.width, e.height);
    }
    if (!lights.empty()) {
        std::fprintf(file, "\n");
    }
    for (const auto& l : lights) {
        if (l.place) {
            std::fprintf(file, "light-place %016llx %u %u area %u at %.4f %.4f %.4f within %.2f",
                         Hex(l.key), l.width, l.height, l.area, l.at[0], l.at[1], l.at[2],
                         l.within);
        } else {
            std::fprintf(file, "light-texture %016llx %u %u", Hex(l.key), l.width, l.height);
        }
        std::fprintf(file, " intensity %.3f reach %.2f colour %.4f %.4f %.4f size %.3f\n",
                     l.intensity, l.reach, l.colour[0], l.colour[1], l.colour[2], l.size);
    }
    std::fclose(file);
}

} // namespace Vulkan
