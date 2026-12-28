// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_mesh_marks.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    shine.force_direction = values[ShineForceDirection] > 0.5f;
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
    if (indexed) {
        return;
    }
    indexed = true;
    marked_models.clear();
    marked_placements.clear();
    odd_keys = false;
    const auto index = [&](const MarkMap& layer) {
        for (const auto& [key, mark] : layer) {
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
    };
    index(marks);
    if (active) {
        index(*active);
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

RtMeshMarks::Mark RtMeshMarks::Applied(u32 entry) const {
    const auto entries = cache.Entries();
    if (entry >= entries.size()) {
        return {};
    }
    IndexMarks();
    const auto& e = entries[entry];
    const u32 instances = std::max(e.key.instances, 1u);
    const bool model = odd_keys || marked_models.contains(
        ModelHash(u32(e.pixel_shader), e.indices / 3 / instances, e.vertices / instances));
    const long box[6] = {Quantized(e.min[0]), Quantized(e.min[1]), Quantized(e.min[2]),
                         Quantized(e.max[0]), Quantized(e.max[1]), Quantized(e.max[2])};
    const bool placed = odd_keys || marked_placements.contains(
        PlacementHash(u32(e.key.shader), u32(e.pixel_shader), e.indices / 3, box));
    if (!model && !placed) {
        return {};
    }
    return Resolve(marks, active, model ? ModelKey(entry) : std::string{},
                   placed ? PlacementKey(entry) : std::string{});
}

int RtMeshMarks::LeafVerdict(u64 shader, u64 pixel_shader, u32 triangles, u32 vertices) const {
    IndexMarks();
    if (!odd_keys && !marked_models.contains(ModelHash(u32(pixel_shader), triangles, vertices))) {
        return 0;
    }
    char key[96];
    std::snprintf(key, sizeof(key), "model %08x %08x %u %u", u32(shader), u32(pixel_shader),
                  triangles, vertices);
    const u32 bits = Resolve(marks, active, key, {}).bits;
    return (bits & NotFoliage) != 0 ? -1 : (bits & Foliage) != 0 ? 1 : 0;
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
        if (const Shine shine = ShineOf(Applied(i).values); shine.on) {
            entry_shines.emplace_back(i, shine);
        }
    }
}

std::vector<RtMeshMarks::WindowLightAt> RtMeshMarks::WindowLights() const {
    std::vector<WindowLightAt> out;
    const auto entries = cache.Entries();
#ifndef BB_PT_PUBLIC
    static const bool timing_on = [] {
        const char* value = std::getenv("BB_PT_WINDOW_TIMING");
        return value && std::strcmp(value, "1") == 0;
    }();
    constexpr u32 MaxTimingLines = 128;
    const bool time_windows = timing_on && window_timing_lines < MaxTimingLines;
    const u64 frame = time_windows ? cache.Frame() : 0;
    if (time_windows) {
        ++window_timing_sample;
        if (window_timing_generation != cache.Generation()) {
            window_timing.clear();
            window_timing_generation = cache.Generation();
        }
    }
    const auto report = [&](const char* event, u32 index, u32 serial, const Rt::Entry* e,
                            bool eligible) {
        if (window_timing_lines >= MaxTimingLines) {
            return;
        }
        ++window_timing_lines;
        char detail[384]{};
        if (e) {
            std::snprintf(detail, sizeof(detail),
                          " created %llu age %llu seen %llu seen_since %llu vs %08x ps %08x "
                          "bounds %d ready %d blockers%s%s%s%s%s%s%s checks %u next %llu",
                          static_cast<unsigned long long>(e->created_frame),
                          static_cast<unsigned long long>(frame - e->created_frame),
                          static_cast<unsigned long long>(e->last_seen),
                          static_cast<unsigned long long>(e->seen_since), u32(e->key.shader),
                          u32(e->pixel_shader), int(e->bounded), int(e->ready),
                          !e->bounded ? " unbounded" : "", e->evicted ? " evicted" : "",
                          e->dynamic ? " dynamic" : "", e->gone ? " gone" : "",
                          e->probation ? " probation" : "", e->hidden ? " hidden" : "",
                          e->superseded ? " superseded" : "", e->checks,
                          static_cast<unsigned long long>(e->next_check));
        }
        std::printf("RT window timing: %s frame %llu gen %llu map %u time %d entry %u serial %u "
                    "eligible %d%s\n",
                    event, static_cast<unsigned long long>(frame),
                    static_cast<unsigned long long>(window_timing_generation), cache.Map(),
                    cache.MapTime(), index, serial, int(eligible), detail);
    };
#endif
    for (const auto& [i, shine] : entry_shines) {
        if (i >= entries.size()) {
            continue;
        }
        const auto& e = entries[i];
        const bool eligible = e.bounded && !e.evicted && !e.dynamic && !e.gone && !e.probation &&
                              !e.hidden && !e.superseded;
#ifndef BB_PT_PUBLIC
        if (time_windows && window_timing_lines < MaxTimingLines) {
            // Report changes to the actual candidate list before it is ranked for beam slots.
            const WindowTimingState now{
                e.serial, window_timing_sample,
                {eligible, e.bounded, e.ready, e.evicted, e.dynamic, e.gone, e.probation,
                 e.hidden, e.superseded}};
            const auto [it, inserted] = window_timing.try_emplace(i, now);
            if (inserted || it->second.serial != e.serial) {
                report("first", i, e.serial, &e, eligible);
            } else if (it->second.flags != now.flags) {
                report(it->second.flags[0] != eligible ? "eligibility" : "state", i, e.serial,
                       &e, eligible);
            }
            it->second = now;
        }
#endif
        if (eligible) {
            out.push_back({i, e.min, e.max, shine});
        }
    }
#ifndef BB_PT_PUBLIC
    if (time_windows) {
        std::erase_if(window_timing, [&](const auto& previous) {
            const auto& [i, state] = previous;
            if (state.sample == window_timing_sample) {
                return false;
            }
            const Rt::Entry* e =
                i < entries.size() && entries[i].serial == state.serial ? &entries[i] : nullptr;
            report("left shining list", i, state.serial, e, false);
            return true;
        });
    }
#endif
    return out;
}

u32 RtMeshMarks::BitsOf(u32 entry, u32& more) const {
    const auto entries = cache.Entries();
    const bool sheet = entry < entries.size() && entries[entry].shape.sheet &&
                       RtGeometryCache::LeafShapeRule();
    const Mark applied = Applied(entry);
    const u32 kinds = applied.bits;
    const auto& values = applied.values;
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
        const u32 light = u32(std::clamp(
            long(std::lround(values[BbSettings::MarkWindowLight] * 16.0f)), 1l, 255l));
        const u32 diffusion = 1u + u32(std::clamp(
            long(std::lround(values[BbSettings::MarkWindowDiffusion] * 63.0f)), 0l, 63l));
        bits |= light << WindowLightShift | diffusion << WindowDiffusionShift;
    }
    if ((bits & Cloth) != 0) {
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
    scoped.clear();
    active = nullptr;
    indexed = false;
    kept_lines.clear();
    const auto path = MarksPath();
    if (FILE* file = std::fopen(path.string().c_str(), "r")) {
        // "<kind> <key>", one kind per line; a tinted-window line carries the window's light
        // and diffusion before the key, then maybe "shine" and its ten values; a point-light
        // line its intensity, reach and colour. A value may be "-" (not stated). A file
        // without the line "format 2" is an older one (ReadMark, FollowModels).
        bool older = true;
        char line[512];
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
            if (!ReadScopedMark(line, older, marks, scoped)) {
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
    int kinds = int(marks.size());
    for (const auto& [where, layer] : scoped) {
        kinds += int(layer.size());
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
    WriteMarks(file, marks, scoped);
    for (const auto& line : kept_lines) {
        std::fprintf(file, "%s\n", line.c_str());
    }
    std::fclose(file);
}

bool RtMeshMarks::UpdateScope() {
    const Scope next{cache.Map(), cache.MapTime()};
    if (next == scope) {
        return false;
    }
    if (pending_save) {
        Save();
        pending_save = false;
        ++lighting_revision;
    }
    ++values_stamp;
    scope = next;
    const auto it = scoped.find(scope);
    const bool had_local = active && !active->empty();
    active = it != scoped.end() && !it->second.empty() ? &it->second : nullptr;
    if (!had_local && !active) {
        return false;
    }
    indexed = false;
    dirty = true;
    ++lighting_revision;
    return true;
}

u32 RtMeshMarks::EditSelection() {
    auto& s = BbSettings::Get();
    const int picked = s.rt_probe_entry;
    const auto entries = cache.Entries();
    const bool valid = picked >= 0 && size_t(picked) < entries.size() && !entries[picked].evicted;
    const u64 serial = valid ? entries[picked].serial : ~0ull;
    const bool local = s.rt_mark_local;
    const bool switched = edit_local != local || edit_entry != picked || edit_serial != serial ||
                          generation != cache.Generation();
    if (switched) {
        edit_local = local;
        edit_entry = picked;
        edit_serial = serial;
        ++values_stamp;
    }
    const std::string model = valid ? ModelKey(u32(picked)) : std::string{};
    const std::string placement = valid ? PlacementKey(u32(picked)) : std::string{};
    const int action = s.rt_mark_action.exchange(0);
    const int edit = s.rt_mark_values_action.exchange(0);
    const bool editable = valid && (!local || (scope.first && scope.second >= 0));
    u32 changed = 0;
    // Discard stale requests after travelling or changing the picked mesh. A completed
    // part of a drag still belongs to its original scope and is saved below.
    if ((action || (edit & 1)) && editable && s.rt_mark_request_stamp == values_stamp) {
        const auto& kind = Kinds[size_t(std::clamp(int(s.rt_mark_kind), 0, int(Kinds.size()) - 1))];
        const bool every = s.rt_mark_scope != 0;
        ValueArray sent;
        for (u32 v = 0; v < Values; ++v) {
            sent[v] = s.rt_mark_values[v];
        }
        if (local && !active) {
            active = &scoped[scope];
        }
        MarkMap* target = local ? active : nullptr;
        const size_t before = target ? target->size() : marks.size();
        if (action) {
            if (ChangeMark(marks, target, model, placement, kind.bit, every, action == 1, sent)) {
                dirty = true;
                indexed = false;
                ++values_stamp;
                pending_save = true;
                std::printf("RT marks: mesh %d (%s) %s %s, area %u time %d\n", picked,
                            (every ? model : placement).c_str(), action == 1 ? "marked" : "unmarked",
                            kind.name, local ? scope.first : 0u, local ? scope.second : -1);
            }
        } else {
            changed = EditValues(marks, target, model, placement, kind.bit, every, sent);
            dirty |= (changed & (WindowSliders | ClothValues)) != 0;
            pending_save |= changed != 0;
        }
        if (before != (target ? target->size() : marks.size())) {
            indexed = false;
            PublishCounts();
        }
    }
    if (pending_save && (switched || action || (edit & 2))) {
        Save();
        pending_save = false;
        ++lighting_revision;
    }

    // The picked mesh always reports the effective kinds. Shared sliders must show
    // the underlying values even when the local override is visible.
    const Mark applied = Resolve(marks, active, model, placement);
    const Mark shown = !local && active ? Resolve(marks, nullptr, model, placement) : applied;
    const Mark shared_model = Resolve(marks, nullptr, model, {});
    const Mark local_model = active ? Resolve(*active, nullptr, model, {}) : Mark{};
    const auto placed = [&](const MarkMap& layer) {
        const auto it = layer.find(placement);
        return it != layer.end() ? it->second : Mark{};
    };
    const Mark specific = active ? placed(*active) : Mark{};
    u32 own = placed(marks).stated;
    if (local) {
        own = (own & ~local_model.stated) | specific.stated;
    }
    s.rt_mark_area = int(scope.first);
    s.rt_mark_time = scope.second;
    s.rt_probe_entry_active_marks = int(applied.bits);
    s.rt_probe_entry_local_models = int(local_model.bits);
    s.rt_probe_entry_local_placements = int(specific.bits);
    s.rt_probe_entry_local = local;
    s.rt_probe_entry_marks = int(shown.bits);
    s.rt_probe_entry_model_marks = int(shared_model.bits | (local ? local_model.bits : 0u));
    s.rt_probe_entry_own = int(own);
    for (u32 v = 0; v < Values; ++v) {
        s.rt_probe_entry_values[v] = shown.values[v];
    }
    s.rt_probe_entry_values_of = valid ? picked : -1;
    s.rt_probe_entry_values_stamp = values_stamp;
    return changed;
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
    const u32 changed_values = EditSelection();
    const int picked = settings.rt_probe_entry;
    const auto entries = cache.Entries();
    const size_t count = std::min<size_t>(entries.size(), Entries);
    // An entry's light when its marks were just applied: its Point light mark's values.
    const auto light_of = [this](u32 entry, u32 bits) {
        EntryLight light;
        if ((bits & PointLight) != 0) {
            const ValueArray values = Applied(entry).values;
            light.intensity = values[BbSettings::MarkPointIntensity];
            light.reach = values[BbSettings::MarkPointReach];
            light.colour = {values[BbSettings::MarkPointR], values[BbSettings::MarkPointG],
                            values[BbSettings::MarkPointB]};
        }
        return light;
    };
    // Point and window lights are kept on the CPU. Their sliders need no GPU upload.
    bool shines_stale = (changed_values & ShineValues) != 0;
    if (!dirty && (changed_values & PointValues) != 0) {
        for (u32 i = 0; i < entry_lights.size() && i < count; ++i) {
            entry_lights[i] = light_of(i, entry_marks[i]);
        }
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
            // A new placement can use the same bits but have a different draw key.
            ++entry_revision;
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
        ++entry_revision;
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
