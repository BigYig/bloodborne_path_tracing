// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_mesh_marks.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <filesystem>

#include "bbport_settings.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/rt_geometry_cache.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

namespace {

/// A file next to the settings (BB_CONFIG's directory), else in the working directory.
std::filesystem::path NextToSettings(const char* name) {
    const char* config = std::getenv("BB_CONFIG");
    const std::filesystem::path dir = config && config[0]
                                          ? std::filesystem::path(config).parent_path()
                                          : std::filesystem::path{};
    return dir / name;
}

std::filesystem::path MarksPath() {
    return NextToSettings("rt_mesh_marks.txt");
}

void TrimLine(std::string& s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
        s.pop_back();
    }
}

RtMeshMarks::Shine ShineOf(const RtMeshMarks::ValueArray& values) {
    using namespace BbSettings;
    RtMeshMarks::Shine shine;
    shine.on = values[ShineOn] > 0.5f;
    shine.intensity = values[ShineIntensity];
    shine.reach = values[ShineReach];
    shine.colour = {values[ShineR], values[ShineG], values[ShineB]};
    shine.heading = values[ShineHeading];
    shine.tilt = values[ShineTilt];
    shine.spread = values[ShineSpread];
    shine.sides = int(values[ShineSides]);
    return shine;
}

} // namespace

RtMeshMarks::RtMeshMarks(const Instance& instance_, Scheduler& scheduler_,
                         const RtGeometryCache& cache_)
    : instance{instance_}, scheduler{scheduler_}, cache{cache_} {
    buffer = RtBuffer::Create(instance, Entries * 8, vk::BufferUsageFlagBits::eTransferDst,
                              RtBuffer::Memory::Device);
    Load();
}

RtMeshMarks::~RtMeshMarks() = default;

vk::Buffer RtMeshMarks::Buffer() const noexcept {
    return buffer && uploaded ? buffer->buffer : vk::Buffer{};
}

u64 RtMeshMarks::Address() const noexcept {
    return buffer && uploaded ? buffer->address : 0;
}

std::string RtMeshMarks::PlacementKey(u32 entry) const {
    return PlacementKeyOf(cache, entry);
}

std::string RtMeshMarks::PlacementKeyOf(const RtGeometryCache& cache, u32 entry) {
    const auto entries = cache.Entries();
    if (entry >= entries.size()) {
        return {};
    }
    const auto& e = entries[entry];
    const auto q = [](float v) { return long(std::lround(v * 20.0f)); }; // 5 cm
    char key[160];
    std::snprintf(key, sizeof(key), "at %08x %08x %u %ld %ld %ld %ld %ld %ld",
                  u32(e.key.shader), u32(e.pixel_shader), e.indices / 3, q(e.min[0]),
                  q(e.min[1]), q(e.min[2]), q(e.max[0]), q(e.max[1]), q(e.max[2]));
    return key;
}

namespace {
u64 Mix(u64 hash, u64 value) {
    return (hash ^ value) * 0x9E3779B97F4A7C15ull + (hash >> 29);
}
/// A model key's part after the vertex shader.
u64 ModelHash(u32 pixel_shader, u32 triangles, u32 vertices) {
    return Mix(Mix(Mix(1, pixel_shader), triangles), vertices);
}
u64 PlacementHash(u32 shader, u32 pixel_shader, u32 triangles, const long* box) {
    u64 hash = Mix(Mix(Mix(2, shader), pixel_shader), triangles);
    for (int i = 0; i < 6; ++i) {
        hash = Mix(hash, u64(s64(box[i])));
    }
    return hash;
}
long Quantized(float v) {
    return long(std::lround(v * 20.0f)); // 5 cm
}
} // namespace

void RtMeshMarks::IndexMarks() const {
    if (indexed == marks.size()) {
        return;
    }
    indexed = marks.size();
    marked_models.clear();
    marked_placements.clear();
    odd_keys = false;
    for (const auto& [key, mark] : marks) {
        unsigned shader = 0, pixel_shader = 0, triangles = 0, vertices = 0;
        long box[6]{};
        if (std::sscanf(key.c_str(), "model %x %x %u %u", &shader, &pixel_shader, &triangles,
                        &vertices) == 4) {
            marked_models.insert(ModelHash(pixel_shader, triangles, vertices));
        } else if (std::sscanf(key.c_str(), "at %x %x %u %ld %ld %ld %ld %ld %ld", &shader,
                               &pixel_shader, &triangles, &box[0], &box[1], &box[2], &box[3],
                               &box[4], &box[5]) == 9) {
            marked_placements.insert(PlacementHash(shader, pixel_shader, triangles, box));
        } else {
            odd_keys = true;
        }
    }
}

std::string RtMeshMarks::ModelKey(u32 entry) const {
    const auto entries = cache.Entries();
    if (entry >= entries.size()) {
        return {};
    }
    const auto& e = entries[entry];
    const u32 instances = std::max(e.key.instances, 1u);
    char key[96];
    std::snprintf(key, sizeof(key), "model %08x %08x %u %u", u32(e.key.shader),
                  u32(e.pixel_shader), e.indices / 3 / instances, e.vertices / instances);
    return key;
}

u32 RtMeshMarks::MarksOf(u32 entry) const {
    u32 bits = 0;
    const auto entries = cache.Entries();
    IndexMarks();
    bool placed = odd_keys;
    if (!placed && entry < entries.size()) {
        const auto& e = entries[entry];
        const long box[6] = {Quantized(e.min[0]), Quantized(e.min[1]), Quantized(e.min[2]),
                             Quantized(e.max[0]), Quantized(e.max[1]), Quantized(e.max[2])};
        placed = marked_placements.contains(
            PlacementHash(u32(e.key.shader), u32(e.pixel_shader), e.indices / 3, box));
    }
    if (placed) {
        if (const std::string key = PlacementKey(entry); !key.empty()) {
            if (const auto it = marks.find(key); it != marks.end()) {
                bits |= it->second.bits;
            }
        }
    }
    if (entry < entries.size()) {
        const auto& e = entries[entry];
        const u32 instances = std::max(e.key.instances, 1u);
        bits |= ModelMarks(e.key.shader, e.pixel_shader, e.indices / 3 / instances,
                           e.vertices / instances);
    }
    return bits;
}

u32 RtMeshMarks::ModelMarks(u64 shader, u64 pixel_shader, u32 triangles, u32 vertices) const {
    if (marks.empty()) {
        return 0;
    }
    IndexMarks();
    if (!odd_keys && !marked_models.contains(ModelHash(u32(pixel_shader), triangles, vertices))) {
        return 0;
    }
    char key[96];
    std::snprintf(key, sizeof(key), "model %08x %08x %u %u", u32(shader), u32(pixel_shader),
                  triangles, vertices);
    u32 bits = 0;
    if (const auto it = marks.find(key); it != marks.end()) {
        bits |= it->second.bits;
    }
    // The same model under another vertex shader: "model <vs> <rest>" with the same rest.
    char rest[64];
    std::snprintf(rest, sizeof(rest), " %08x %u %u", u32(pixel_shader), triangles, vertices);
    const std::string_view tail{rest};
    for (const auto& [other, mark] : marks) {
        if (other.size() == 6 + 8 + tail.size() && other.compare(0, 6, "model ") == 0 &&
            other.compare(14, tail.size(), tail) == 0) {
            bits |= mark.bits;
        }
    }
    return bits;
}

int RtMeshMarks::LeafVerdict(u64 shader, u64 pixel_shader, u32 triangles, u32 vertices) const {
    const u32 bits = ModelMarks(shader, pixel_shader, triangles, vertices);
    return (bits & NotFoliage) != 0 ? -1 : (bits & Foliage) != 0 ? 1 : 0;
}

std::string RtMeshMarks::MarkedModelKey(u32 entry, u32 bit) const {
    const std::string own = ModelKey(entry);
    if (own.empty()) {
        return {};
    }
    if (const auto it = marks.find(own); it != marks.end() && (it->second.bits & bit) != 0) {
        return own;
    }
    // "model <vs> <rest>": the same rest under another vertex shader.
    const std::string_view tail = std::string_view{own}.substr(14);
    std::string found;
    for (const auto& [other, mark] : marks) {
        if ((mark.bits & bit) != 0 && other.size() == own.size() &&
            other.compare(0, 6, "model ") == 0 && other.compare(14, tail.size(), tail) == 0 &&
            (found.empty() || other < found)) {
            found = other;
        }
    }
    return found;
}

RtMeshMarks::ValueArray RtMeshMarks::ModelValues(u32 entry, u32 bits) const {
    ValueArray out = BbSettings::MarkDefaults;
    for (const u32 bit : ValueKinds) {
        const std::string key = (bits & bit) != 0 ? MarkedModelKey(entry, bit) : std::string{};
        const auto it = marks.find(key);
        if (key.empty() || it == marks.end()) {
            continue;
        }
        for (u32 v = 0; v < Values; ++v) {
            if ((it->second.stated & ValuesOfKind(bit)) >> v & 1) {
                out[v] = it->second.values[v];
            }
        }
    }
    return out;
}

RtMeshMarks::ValueArray RtMeshMarks::ValuesOf(u32 entry, u32 bits) const {
    ValueArray out = ModelValues(entry, bits);
    const std::string placement = PlacementKey(entry);
    if (const auto it = marks.find(placement); !placement.empty() && it != marks.end()) {
        for (u32 v = 0; v < Values; ++v) {
            if ((it->second.stated & ValuesOfKind(bits)) >> v & 1) {
                out[v] = it->second.values[v];
            }
        }
    }
    return out;
}

u32 RtMeshMarks::OwnValues(u32 entry) const {
    const std::string placement = PlacementKey(entry);
    const auto it = marks.find(placement);
    return !placement.empty() && it != marks.end() ? it->second.stated : 0u;
}

u32 RtMeshMarks::EditValues(u32 entry, u32 bit, const ValueArray& sent) {
    const std::string placement = PlacementKey(entry), model = MarkedModelKey(entry, bit);
    const auto own = marks.find(placement);
    const bool placed =
        !placement.empty() && own != marks.end() && (own->second.bits & bit) != 0;
    if (!placed && model.empty()) {
        return 0;
    }
    const ValueArray now = ValuesOf(entry, bit);
    u32 changed = 0;
    for (u32 v = 0; v < Values; ++v) {
        if ((ValuesOfKind(bit) >> v & 1) != 0 && Kept(v, sent[v]) != now[v]) {
            changed |= GroupOf(v);
        }
    }
    if (changed == 0) {
        return 0;
    }
    // The placement's part: what it already states, or all of it with "This mesh only".
    u32 mine = placed ? changed & own->second.stated : 0u;
    if (model.empty() || (BbSettings::Get().rt_mark_scope == 0 && !placement.empty())) {
        mine = changed;
    }
    if (mine != 0) {
        const ValueArray under = ModelValues(entry, bit);
        Mark& mark = marks[placement];
        if ((mark.bits & bit) == 0) {
            mark.bits |= bit;
            std::printf("RT marks: mesh %u (%s) takes values of its own, the rest its model's\n",
                        entry, placement.c_str());
        }
        State(mark, mine, sent, model.empty() ? nullptr : &under);
    }
    if (const u32 shared = changed & ~mine; shared != 0) {
        State(marks[model], shared, sent, nullptr);
    }
    // The base mark (the model's, else the placement's) states a window's light in full, so a
    // later change of the defaults leaves it as it is.
    Mark& base = marks[model.empty() ? placement : model];
    if ((base.stated & ShineValues) != 0) {
        base.stated |= ShineValues;
    }
    return changed;
}

bool RtMeshMarks::TakeKind(const std::string& key, u32 bit) {
    const auto it = marks.find(key);
    if (key.empty() || it == marks.end() || (it->second.bits & bit) == 0) {
        return false;
    }
    Mark& mark = it->second;
    mark.bits &= ~bit;
    for (u32 v = 0; v < Values; ++v) {
        if ((ValuesOfKind(bit) >> v & 1) != 0) {
            mark.values[v] = BbSettings::MarkDefaults[v];
        }
    }
    mark.stated &= ~ValuesOfKind(bit);
    if (mark.bits == 0) {
        marks.erase(it);
    }
    indexed = ~size_t(0);
    return true;
}

std::vector<RtMeshMarks::PointLightAt> RtMeshMarks::PointLights() const {
    std::vector<PointLightAt> out;
    const auto entries = cache.Entries();
    const size_t count = std::min({entries.size(), entry_marks.size(), entry_lights.size()});
    const auto times = [](const std::array<float, 3>& colour, float intensity) {
        return std::array<float, 3>{colour[0] * intensity, colour[1] * intensity,
                                    colour[2] * intensity};
    };
    for (u32 i = 0; i < count; ++i) {
        if ((entry_marks[i] & PointLight) == 0) {
            continue;
        }
        const auto& light = entry_lights[i];
        const auto& e = entries[i];
        if (!e.bounded || e.evicted || e.dynamic || e.gone || e.probation) {
            continue;
        }
        const float size =
            std::max({e.max[0] - e.min[0], e.max[1] - e.min[1], e.max[2] - e.min[2]});
        out.push_back({i,
                       {0.5f * (e.min[0] + e.max[0]), e.max[1] + FlameAbove,
                        0.5f * (e.min[2] + e.max[2])},
                       light.intensity,
                       light.reach,
                       times(light.colour, light.intensity),
                       size});
    }
    return out;
}

std::array<float, 3> RtMeshMarks::Shine::Direction() const {
    constexpr float ToRadians = 3.14159265f / 180.0f;
    const float level = std::cos(tilt * ToRadians);
    return {level * std::sin(heading * ToRadians), -std::sin(tilt * ToRadians),
            level * std::cos(heading * ToRadians)};
}

void RtMeshMarks::Shine::Aim(const std::array<float, 3>& direction) {
    constexpr float ToDegrees = 180.0f / 3.14159265f;
    const float length = std::hypot(direction[0], direction[1], direction[2]);
    if (!(length > 1e-6f)) {
        return;
    }
    tilt = std::asin(std::clamp(-direction[1] / length, -1.0f, 1.0f)) * ToDegrees;
    if (std::hypot(direction[0], direction[2]) > 1e-4f * length) {
        heading = std::atan2(direction[0], direction[2]) * ToDegrees;
        heading += heading < 0.0f ? 360.0f : 0.0f;
    }
}

void RtMeshMarks::RefreshShines() {
    entry_shines.clear();
    for (u32 i = 0; i < entry_marks.size(); ++i) {
        if ((entry_marks[i] & TintedWindow) == 0) {
            continue;
        }
        if (const Shine shine = ShineOf(ValuesOf(i, TintedWindow)); shine.on) {
            entry_shines.emplace_back(i, shine);
        }
    }
}

std::vector<RtMeshMarks::WindowLightAt> RtMeshMarks::WindowLights() const {
    std::vector<WindowLightAt> out;
    const auto entries = cache.Entries();
    for (const auto& [i, shine] : entry_shines) {
        if (i >= entries.size()) {
            continue;
        }
        const auto& e = entries[i];
        if (e.bounded && !e.evicted && !e.dynamic && !e.gone && !e.probation && !e.hidden &&
            !e.superseded) {
            out.push_back({i, e.min, e.max, shine});
        }
    }
    return out;
}

u32 RtMeshMarks::BitsOf(u32 entry, u32& more) const {
    const auto entries = cache.Entries();
    const bool sheet = entry < entries.size() && entries[entry].shape.sheet &&
                       RtGeometryCache::LeafShapeRule();
    const u32 kinds = marks.empty() ? 0u : MarksOf(entry);
    if (!show_hidden && (kinds & Hidden) != 0) {
        // Hide takes precedence over the mesh's materials and lights. The file and the
        // editor retain all its marks so temporary reveal can restore them.
        more = Hidden >> MoreShift;
        return 0;
    }
    more = (kinds & ~Hidden) >> MoreShift;
    u32 bits = kinds & FirstKinds;
    if ((bits & TintedWindow) != 0) {
        // The window's sliders: its light in the top byte (rt_bounce.comp WindowScale), its
        // diffusion in bits 17-23 (WindowDiffusion).
        const ValueArray values = ValuesOf(entry, TintedWindow);
        const u32 light = u32(std::clamp(
            long(std::lround(values[BbSettings::MarkWindowLight] * 16.0f)), 1l, 255l));
        const u32 diffusion = 1u + u32(std::clamp(
            long(std::lround(values[BbSettings::MarkWindowDiffusion] * 63.0f)), 0l, 63l));
        bits |= light << WindowLightShift | diffusion << WindowDiffusionShift;
    }
    if ((bits & Cloth) != 0) {
        const ValueArray values = ValuesOf(entry, Cloth);
        const auto packed = [](float x) {
            return 1u + u32(std::clamp(long(std::lround(x * 126.0f)), 0l, 126l));
        };
        bits |= packed(values[BbSettings::MarkClothThrough]) << ClothThroughShift;
        if ((bits & TintedWindow) == 0) {
            bits |= packed(values[BbSettings::MarkClothSheen]) << ClothSheenShift;
        }
    }
    return bits | (sheet ? SheetNotLeaf : 0u);
}

u64 RtMeshMarks::StateOf(u32 entry) const {
    const auto& e = cache.Entries()[entry];
    return u64(e.serial) << 8 | (e.bounded ? 1u : 0u) | (e.shape.sheet ? 2u : 0u);
}

std::optional<u32> RtMeshMarks::CurrentEntryMarks(u32 entry) const {
    const auto entries = cache.Entries();
    if (generation != cache.Generation() || entry >= entries.size() ||
        entry >= marked_entries || entry >= entry_marks.size() || entry >= entry_states.size() ||
        !entries[entry].bounded ||
        entry_states[entry] != StateOf(entry)) {
        return std::nullopt;
    }
    return entry_marks[entry];
}

bool RtMeshMarks::HasHidden() const {
    return has_hidden && generation == cache.Generation();
}

bool RtMeshMarks::IsHidden(u32 entry) const {
    return HasHidden() && entry < entry_more.size() &&
           (entry_more[entry] & (Hidden >> MoreShift)) != 0 &&
           CurrentEntryMarks(entry).has_value() && !cache.Entries()[entry].evicted;
}

void RtMeshMarks::Load() {
    marks.clear();
    indexed = ~size_t(0);
    kept_lines.clear();
    const auto path = MarksPath();
    if (FILE* file = std::fopen(path.string().c_str(), "r")) {
        // "<kind> <key>", one kind per line; a tinted-window line carries the window's light
        // and diffusion before the key, then maybe "shine" and its ten values; a point-light
        // line its intensity, reach and colour. A value may be "-" (not stated). A file
        // without the line "format 2" is an older one (ReadMark, FollowModels).
        bool older = true;
        char line[256];
        while (std::fgets(line, sizeof(line), file)) {
            char name[32] = {};
            int used = 0;
            if (line[0] == '#' || std::sscanf(line, "%31s %n", name, &used) != 1) {
                continue;
            }
            if (std::strcmp(name, "format") == 0) {
                older = false;
                continue;
            }
            if (std::strcmp(name, "placed-light") == 0) {
                // Placed lights live in rt_areas.txt; RtAreaLights takes these lines over before
                // this file is read. A line still here could not be moved (that file was not
                // writable) and is kept as it is.
                std::string kept = line;
                TrimLine(kept);
                kept_lines.push_back(std::move(kept));
                continue;
            }
            if (ReadMark(line, older, marks) == nullptr) {
                std::printf("RT marks: a line not understood in %s: %s", path.string().c_str(),
                            line);
            }
        }
        std::fclose(file);
        if (const int followed = older ? FollowModels(marks) : 0; followed > 0) {
            std::printf("RT marks: an older file: %d meshes' own marks keep only the values "
                        "unlike their models'\n",
                        followed);
        }
    } else {
        // The older foliage-only file rt_foliage_tags.txt: "<1 foliage | 2 not> <placement key
        // without 'at'>".
        const auto old = NextToSettings("rt_foliage_tags.txt");
        if (FILE* file = std::fopen(old.string().c_str(), "r")) {
            char line[256];
            while (std::fgets(line, sizeof(line), file)) {
                unsigned mark = 0;
                int used = 0;
                if (line[0] == '#' || std::sscanf(line, "%u %n", &mark, &used) != 1 ||
                    (mark != Foliage && mark != NotFoliage)) {
                    continue;
                }
                std::string key = std::string("at ") + (line + used);
                TrimLine(key);
                marks[key].bits |= mark;
            }
            std::fclose(file);
            std::printf("RT marks: %zu marks taken over from %s\n", marks.size(),
                        old.string().c_str());
            Save();
        }
    }
    PublishCounts();
    std::printf("RT marks: %d marked meshes and models from %s\n",
                int(BbSettings::Get().rt_mark_count), path.string().c_str());
}

void RtMeshMarks::PublishCounts() const {
    int kinds = 0;
    for (const auto& [key, mark] : marks) {
        kinds += mark.bits != 0 ? 1 : 0;
    }
    BbSettings::Get().rt_mark_count = kinds;
}

void RtMeshMarks::Save() const {
    const auto path = MarksPath();
    FILE* file = std::fopen(path.string().c_str(), "w");
    if (!file) {
        std::printf("RT marks: cannot write %s\n", path.string().c_str());
        return;
    }
    WriteMarks(file, marks);
    for (const auto& line : kept_lines) {
        std::fprintf(file, "%s\n", line.c_str());
    }
    std::fclose(file);
}

void RtMeshMarks::Record() {
    if (!buffer) {
        return;
    }
    auto& settings = BbSettings::Get();
    const bool reveal = settings.rt_show_hidden_meshes;
    if (reveal != show_hidden) {
        show_hidden = reveal;
        dirty = true;
    }
    const int picked = settings.rt_probe_entry;
    const u32 kind_bit =
        Kinds[size_t(std::clamp(int(settings.rt_mark_kind), 0, int(Kinds.size()) - 1))].bit;
    ValueArray sent;
    for (u32 v = 0; v < Values; ++v) {
        sent[v] = settings.rt_mark_values[v];
    }
    // The menu's request on the picked mesh: 1 add, 2 remove the chosen kind.
    if (const int action = settings.rt_mark_action.exchange(0); action != 0 && picked >= 0) {
        const auto& kind = *std::ranges::find(Kinds, kind_bit, &Kind::bit);
        const bool model = settings.rt_mark_scope != 0;
        const std::string key = model ? ModelKey(u32(picked)) : PlacementKey(u32(picked));
        int removed = 0;
        if (!key.empty()) {
            if (action == 1) {
                // A new mark takes the sliders' values (a window's own light is set up later);
                // on one copy of a marked model, only those that differ from its model's.
                const bool over = !model && !MarkedModelKey(u32(picked), kind.bit).empty();
                const ValueArray under = ModelValues(u32(picked), kind.bit);
                auto& mark = marks[key];
                if ((mark.bits & kind.bit) == 0) {
                    mark.bits |= kind.bit;
                    State(mark, ValuesOfKind(kind.bit) & ~ShineValues, sent,
                          over ? &under : nullptr);
                }
            } else {
                // Removing takes the kind off the mesh's own mark and, with "Every copy of its
                // model", off its model's, under whichever vertex shader it was marked.
                removed += TakeKind(PlacementKey(u32(picked)), kind.bit) ? 1 : 0;
                while (model && TakeKind(MarkedModelKey(u32(picked), kind.bit), kind.bit)) {
                    ++removed;
                }
            }
            Save();
            dirty = true;
            ++values_stamp;
            PublishCounts();
            if (action == 1) {
                std::printf("RT marks: mesh %d (%s) marked %s\n", picked, key.c_str(), kind.name);
            } else if (removed > 0) {
                std::printf("RT marks: mesh %d (%s) unmarked %s (%d marks)\n", picked,
                            key.c_str(), kind.name, removed);
            } else {
                std::printf("RT marks: mesh %d (%s) has no %s mark %s\n", picked, key.c_str(),
                            kind.name,
                            (MarksOf(u32(picked)) & kind.bit) != 0
                                ? "of its own: its model's stays (Every copy of its model)"
                                : "to remove");
            }
        }
    }
    const auto entries = cache.Entries();
    const size_t count = std::min<size_t>(entries.size(), Entries);
    // An entry's light when its marks were just applied: its Point light mark's values.
    const auto light_of = [this](u32 entry, u32 bits) {
        EntryLight light;
        if ((bits & PointLight) != 0) {
            const ValueArray values = ValuesOf(entry, PointLight);
            light.intensity = values[BbSettings::MarkPointIntensity];
            light.reach = values[BbSettings::MarkPointReach];
            light.colour = {values[BbSettings::MarkPointR], values[BbSettings::MarkPointG],
                            values[BbSettings::MarkPointB]};
        }
        return light;
    };
    // The sliders on a marked mesh: 1 puts their values on its mark now (every change while
    // dragging), 2 saves the file (the drag's end); both bits may come at once. A window's
    // own light and a point light's values are used on the host only (RtBounce), so the buffer
    // is not uploaded again for them.
    bool shines_stale = false;
    if (const int edit = settings.rt_mark_values_action.exchange(0); edit != 0 && picked >= 0) {
        if ((edit & 1) != 0) {
            const u32 changed = EditValues(u32(picked), kind_bit, sent);
            dirty = dirty || (changed & (WindowSliders | ClothValues)) != 0;
            shines_stale = (changed & ShineValues) != 0;
            for (u32 i = 0; (changed & PointValues) != 0 && i < entry_lights.size() && i < count;
                 ++i) {
                entry_lights[i] = light_of(i, entry_marks[i]);
            }
        }
        if ((edit & 2) != 0) {
            Save();
            const ValueArray now = ValuesOf(u32(picked), kind_bit);
            const int own = MarkedModelKey(u32(picked), kind_bit).empty()
                                ? 0
                                : std::popcount(OwnValues(u32(picked)) & ValuesOfKind(kind_bit));
            using namespace BbSettings;
            if (kind_bit == TintedWindow) {
                std::printf("RT marks: mesh %d window light %.2f, diffusion %.2f; shine %s: "
                            "intensity %.2f, reach %.1f m, colour (%.2f %.2f %.2f), beam heading "
                            "%.1f, tilt %.1f down, spread %.1f degrees, %d sides; %d of these "
                            "values its own\n",
                            picked, now[MarkWindowLight], now[MarkWindowDiffusion],
                            now[ShineOn] > 0.5f ? "on" : "off", now[ShineIntensity],
                            now[ShineReach], now[ShineR], now[ShineG], now[ShineB],
                            now[ShineHeading], now[ShineTilt], now[ShineSpread],
                            int(now[ShineSides]), own);
            } else if (kind_bit == PointLight) {
                std::printf("RT marks: mesh %d point light intensity %.2f, reach %.2f m, colour "
                            "(%.2f %.2f %.2f); %d of these values its own\n",
                            picked, now[MarkPointIntensity], now[MarkPointReach], now[MarkPointR],
                            now[MarkPointG], now[MarkPointB], own);
            } else if (kind_bit == Cloth) {
                std::printf("RT marks: mesh %d cloth lets %.2f of the light through, sheen "
                            "%.2f; %d of these values its own\n",
                            picked, now[MarkClothThrough], now[MarkClothSheen], own);
            }
        }
    }
    settings.rt_probe_entry_marks = picked >= 0 ? int(MarksOf(u32(picked))) : 0;
    {
        // The picked mesh's values for the menu; the stamp last, once they are all there.
        const ValueArray values =
            picked >= 0 ? ValuesOf(u32(picked)) : ValueArray{BbSettings::MarkDefaults};
        u32 from_model = 0;
        for (u32 v = 0; v < Values; ++v) {
            settings.rt_probe_entry_values[v] = values[v];
        }
        for (const u32 bit : ValueKinds) {
            from_model |= picked >= 0 && !MarkedModelKey(u32(picked), bit).empty() ? bit : 0u;
        }
        settings.rt_probe_entry_model_marks = int(from_model);
        settings.rt_probe_entry_own = picked >= 0 ? int(OwnValues(u32(picked))) : 0;
        settings.rt_probe_entry_values_of = picked;
        settings.rt_probe_entry_values_stamp = values_stamp;
    }

    if (picked >= 0 && size_t(picked) < count) {
        const auto& shape = entries[picked].shape;
        settings.rt_probe_entry_shape = !shape.measured ? 0 : shape.sheet ? 2 : 1;
        settings.rt_probe_entry_triangle = shape.typical;
    } else {
        settings.rt_probe_entry_shape = 0;
    }
    if (!dirty && uploaded && entries.size() == marked_entries &&
        generation == cache.Generation()) {
        // Re-apply the marks of entries whose slot was reused, whose box came back (placement
        // keys) or whose shape was measured since. Otherwise a slot reused at the 16384-entry
        // cap would keep the evicted entry's marks.
        bool changed = false;
        for (u32 i = 0; i < count; ++i) {
            const u64 state = StateOf(i);
            if (state == entry_states[i]) {
                continue;
            }
            entry_states[i] = state;
            shines_stale = true;
            u32 more = 0;
            const u32 bits = BitsOf(i, more);
            entry_lights[i] = light_of(i, bits);
            if (bits == entry_marks[i] && more == entry_more[i]) {
                continue;
            }
            entry_marks[i] = bits;
            entry_more[i] = more;
            changed = true;
        }
        if (shines_stale) {
            RefreshShines();
        }
        if (!changed) {
            return;
        }
    } else {
        dirty = false;
        marked_entries = entries.size();
        generation = cache.Generation();
        entry_marks.assign(Entries, 0u);
        entry_more.assign(Entries, 0u);
        entry_states.assign(Entries, ~0ull);
        entry_lights.assign(Entries, {});
        for (u32 i = 0; i < count; ++i) {
            entry_states[i] = StateOf(i);
            entry_marks[i] = BitsOf(i, entry_more[i]);
            entry_lights[i] = light_of(i, entry_marks[i]);
        }
        RefreshShines();
    }
    u32 applied = 0; // marked kinds only, not the sheet bit or the sliders packed above them
    has_hidden = false;
    for (u32 i = 0; i < Entries; ++i) {
        applied += (entry_marks[i] & FirstKinds) != 0 || entry_more[i] != 0 ? 1 : 0;
        has_hidden |= (entry_more[i] & (Hidden >> MoreShift)) != 0;
    }
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    // The last frame's passes may still read the marks (write after read), then the update
    // before this frame's reads.
    const vk::MemoryBarrier2 before{.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                    .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    // The whole buffer, so other areas' marks are cleared; each half is 64 KiB, updateBuffer's
    // limit.
    cmdbuf.updateBuffer(buffer->buffer, 0, Entries * 4, entry_marks.data());
    cmdbuf.updateBuffer(buffer->buffer, Entries * 4, Entries * 4, entry_more.data());
    const vk::MemoryBarrier2 after{.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                                   .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                   .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                   .dstAccessMask = vk::AccessFlagBits2::eShaderRead};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    uploaded = true;
    if (applied != logged_applied) {
        logged_applied = applied;
        std::printf("RT marks: %u cache entries carry a mark\n", applied);
    }
}

} // namespace Vulkan
