// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the mesh marks' file (rt_mesh_marks.txt) and the values a mark states.
#include "video_core/renderer_vulkan/rt_mesh_marks.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <string_view>

namespace Vulkan {

namespace {

/// One value of a mark's line: a number, or "-" (not stated). False for neither; `at` stays.
bool ReadValue(const char*& at, float& value, bool& stated) {
    if (at[0] == '-' && (at[1] == ' ' || at[1] == '\0' || at[1] == '\n' || at[1] == '\r')) {
        stated = false;
        for (++at; *at == ' '; ++at) {
        }
        return true;
    }
    int used = 0;
    if (std::sscanf(at, "%f %n", &value, &used) != 1 || used == 0) {
        return false;
    }
    stated = true;
    at += used;
    return true;
}

std::string_view TakeWord(std::string_view& line) {
    constexpr std::string_view whitespace = " \t\r\n";
    line.remove_prefix(std::min(line.find_first_not_of(whitespace), line.size()));
    const size_t end = std::min(line.find_first_of(whitespace), line.size());
    const auto word = line.substr(0, end);
    line.remove_prefix(end);
    return word;
}

template <typename T>
bool ReadNumber(std::string_view word, T& value, int base = 10) {
    if (word.empty()) {
        return false;
    }
    const auto end = word.data() + word.size();
    const auto result = std::from_chars(word.data(), end, value, base);
    return result.ec == std::errc{} && result.ptr == end;
}

// Model keys can differ in vertex shader when the same prop is drawn another way.
constexpr size_t ModelSuffix = 14;

bool IsModel(std::string_view key) {
    return key.starts_with("model ") && key.size() > ModelSuffix && key[ModelSuffix] == ' ';
}

bool SameModel(std::string_view model, std::string_view key) {
    return key.size() == model.size() && IsModel(key) &&
           key.substr(ModelSuffix) == model.substr(ModelSuffix);
}

bool IsMarkKey(std::string_view key) {
    const auto type = TakeWord(key);
    u32 shader = 0, triangles = 0, vertices = 0;
    if ((type != "at" && type != "model") || !ReadNumber(TakeWord(key), shader, 16) ||
        !ReadNumber(TakeWord(key), shader, 16) || !ReadNumber(TakeWord(key), triangles)) {
        return false;
    }
    if (type == "model") {
        return ReadNumber(TakeWord(key), vertices) && TakeWord(key).empty();
    }
    for (int i = 0; i < 6; ++i) {
        long coordinate = 0;
        if (!ReadNumber(TakeWord(key), coordinate)) {
            return false;
        }
    }
    return TakeWord(key).empty();
}

} // namespace

float RtMeshMarks::Kept(u32 value, float x) {
    using namespace BbSettings;
    switch (value) {
    case MarkWindowLight:
    case MarkPointIntensity:
    case MarkPointReach:
        return x > 0.0f ? x : MarkDefaults[value];
    case MarkWindowDiffusion:
    case MarkClothThrough:
    case MarkClothSheen:
    case ShineR:
    case ShineG:
    case ShineB:
        return std::clamp(x, 0.0f, 1.0f);
    case ShineOn:
    case ShineForceDirection:
        return x > 0.5f ? 1.0f : 0.0f;
    case ShineIntensity:
        return std::clamp(x, 0.0f, 256.0f);
    case ShineReach:
        return std::clamp(x, 0.5f, 200.0f);
    case ShineHeading:
        return std::clamp(x, 0.0f, 360.0f);
    case ShineTilt:
        return std::clamp(x, -89.0f, 89.0f);
    case ShineSpread:
        return std::clamp(x, 0.0f, 45.0f);
    case ShineSides:
        return x > 3.0f ? 4.0f : x > 1.5f ? 2.0f : 1.0f;
    default:
        return x;
    }
}

void RtMeshMarks::State(Mark& mark, u32 fields, const ValueArray& from, const ValueArray* under) {
    for (u32 v = 0; v < Values; ++v) {
        if ((fields >> v & 1) == 0) {
            continue;
        }
        bool own = under == nullptr;
        for (u32 g = 0; g < Values && !own; ++g) {
            own = (GroupOf(v) >> g & 1) != 0 && Kept(g, from[g]) != (*under)[g];
        }
        mark.values[v] = own ? Kept(v, from[v]) : BbSettings::MarkDefaults[v];
        mark.stated = own ? mark.stated | 1u << v : mark.stated & ~(1u << v);
    }
}

const RtMeshMarks::Kind* RtMeshMarks::ReadMark(const char* line, bool older, MarkMap& marks) {
    char name[32] = {};
    int used = 0;
    if (std::sscanf(line, "%31s %n", name, &used) != 1) {
        return nullptr;
    }
    const auto kind = std::ranges::find_if(
        Kinds, [&](const Kind& k) { return std::strcmp(k.name, name) == 0; });
    if (kind == Kinds.end()) {
        return nullptr;
    }
    const char* at = line + used;
    Mark read;
    // Values in a row, as many as the line holds.
    const auto take = [&](u32 first, u32 count) {
        for (u32 v = first; v < first + count; ++v) {
            float value = 0.0f;
            bool stated = false;
            if (!ReadValue(at, value, stated)) {
                return false;
            }
            if (stated) {
                read.values[v] = Kept(v, value);
                read.stated |= 1u << v;
            }
        }
        return true;
    };
    if (kind->bit == TintedWindow) {
        take(BbSettings::MarkWindowLight, 2);
        int shine = -1;
        std::sscanf(at, "shine %n", &shine);
        if (shine > 0) {
            at += shine;
            if (!take(BbSettings::ShineOn, 10)) {
                return nullptr;
            }
            // Older shine rows end with the key. An omitted direction override inherits.
            std::string_view rest{at};
            if (TakeWord(rest) == "force-direction") {
                const auto direction = TakeWord(rest);
                if (direction != "0" && direction != "1") {
                    return nullptr;
                }
                read.values[BbSettings::ShineForceDirection] = direction == "1" ? 1.0f : 0.0f;
                read.stated |= ShineDirectionOverride;
                constexpr std::string_view whitespace = " \t\r\n";
                rest.remove_prefix(std::min(rest.find_first_not_of(whitespace), rest.size()));
                if (!IsMarkKey(rest)) {
                    return nullptr;
                }
                at = rest.data();
            }
        }
    } else if (kind->bit == PointLight) {
        take(BbSettings::MarkPointIntensity, 5);
    } else if (kind->bit == Cloth) {
        take(BbSettings::MarkClothThrough, 2); // a line may omit the sheen (not stated)
    }
    std::string key = at;
    while (!key.empty() && (key.back() == '\n' || key.back() == '\r' || key.back() == ' ')) {
        key.pop_back();
    }
    const u32 fields = ValuesOfKind(kind->bit);
    Mark& mark = marks[key];
    mark.bits |= kind->bit;
    for (u32 v = 0; v < Values; ++v) {
        if ((fields >> v & 1) != 0) {
            mark.values[v] = read.values[v];
        }
    }
    // In an older file a placed mesh states all original values, including their defaults.
    const bool whole = older && key.starts_with("at ");
    mark.stated = (mark.stated & ~fields) | read.stated |
                  (whole ? fields & ~ShineDirectionOverride : 0u);
    return &*kind;
}

bool RtMeshMarks::ReadScopedMark(const char* line, bool older, MarkMap& shared,
                                ScopedMarks& scoped) {
    std::string_view rest{line};
    if (TakeWord(rest) != "area") {
        return ReadMark(line, older, shared) != nullptr;
    }
    u32 area = 0;
    int time = -1;
    if (!ReadNumber(TakeWord(rest), area) || area == 0 || TakeWord(rest) != "time" ||
        !ReadNumber(TakeWord(rest), time) || time < 0) {
        return false;
    }

    // Check the whole row before creating a scope. Scoped rows always use format 2 values.
    MarkMap parsed;
    const Kind* kind = ReadMark(rest.data(), false, parsed);
    if (kind == nullptr) {
        return false;
    }
    const auto& [key, read] = *parsed.begin();
    if (!IsMarkKey(key)) {
        return false;
    }
    auto& mark = scoped[{area, time}][key];
    mark.bits |= read.bits;
    const u32 fields = ValuesOfKind(kind->bit);
    mark.stated = (mark.stated & ~fields) | read.stated;
    for (u32 v = 0; v < Values; ++v) {
        if ((fields >> v & 1) != 0) {
            mark.values[v] = read.values[v];
        }
    }
    return true;
}

u32 RtMeshMarks::Conflicts(u32 bits) {
    constexpr u32 GlassKinds = Glass | Mirror | NotGlass;
    return ((bits & Foliage) != 0 ? NotFoliage : 0u) |
           ((bits & NotFoliage) != 0 ? Foliage : 0u) |
           ((bits & Glass) != 0 ? GlassKinds & ~Glass : 0u) |
           ((bits & Mirror) != 0 ? GlassKinds & ~Mirror : 0u) |
           ((bits & NotGlass) != 0 ? GlassKinds & ~NotGlass : 0u);
}

std::string RtMeshMarks::FindModel(const MarkMap& layer, const std::string& model, u32 bit) {
    if (model.empty()) {
        return {};
    }
    if (const auto it = layer.find(model); it != layer.end() && (it->second.bits & bit) != 0) {
        return model;
    }
    const std::string* found = nullptr;
    if (IsModel(model)) {
        for (const auto& [key, mark] : layer) {
            if ((mark.bits & bit) != 0 && SameModel(model, key) &&
                (found == nullptr || key < *found)) {
                found = &key;
            }
        }
    }
    return found != nullptr ? *found : std::string{};
}

RtMeshMarks::Mark RtMeshMarks::Resolve(const MarkMap& shared, const MarkMap* local,
                                      const std::string& model, const std::string& placement) {
    Mark result;
    const auto overlay = [&](const Mark& mark, u32 fields) {
        fields &= mark.stated;
        result.stated |= fields;
        for (u32 v = 0; v < Values; ++v) {
            if ((fields >> v & 1) != 0) {
                result.values[v] = mark.values[v];
            }
        }
    };
    // In each layer, choose one model per value kind before applying the placement's fields.
    // The local layer then overlays the shared result, including when only its model is marked.
    const auto apply = [&](const MarkMap& layer, bool scoped) {
        u32 bits = 0;
        if (!model.empty()) {
            std::array<const MarkMap::value_type*, ValueKinds.size()> selected{};
            const auto use_model = [&](const MarkMap::value_type& entry) {
                const auto& [key, mark] = entry;
                bits |= mark.bits;
                for (size_t i = 0; i < ValueKinds.size(); ++i) {
                    const auto* current = selected[i];
                    if ((mark.bits & ValueKinds[i]) != 0 &&
                        (current == nullptr || key == model ||
                         (current->first != model && key < current->first))) {
                        selected[i] = &entry;
                    }
                }
            };
            if (const auto it = layer.find(model); it != layer.end()) {
                use_model(*it);
            }
            if (IsModel(model)) {
                for (const auto& entry : layer) {
                    if (entry.first != model && SameModel(model, entry.first)) {
                        use_model(entry);
                    }
                }
            }
            for (size_t i = 0; i < ValueKinds.size(); ++i) {
                if (selected[i] != nullptr) {
                    overlay(selected[i]->second, ValuesOfKind(ValueKinds[i]));
                }
            }
        }
        if (!placement.empty()) {
            if (const auto it = layer.find(placement); it != layer.end()) {
                // A pane's explicit placement takes precedence over its model even in
                // the shared layer. Preserve the existing scope rules for other kinds.
                const u32 mask = scoped ? ~0u : (Glass | Mirror | NotGlass);
                bits &= ~Conflicts(it->second.bits & mask);
                bits |= it->second.bits;
                overlay(it->second, ValuesOfKind(it->second.bits));
            }
        }
        if (scoped) {
            result.bits &= ~Conflicts(bits);
        }
        result.bits |= bits;
    };
    apply(shared, false);
    if (local != nullptr) {
        apply(*local, true);
    }
    // Old files can contain conflicting marks on the same key.
    if (result.bits & NotGlass) {
        result.bits &= ~(Glass | Mirror);
    } else if (result.bits & Mirror) {
        result.bits &= ~Glass;
    }
    return result;
}

bool RtMeshMarks::ChangeMark(MarkMap& shared, MarkMap* local, const std::string& model,
                             const std::string& placement, u32 bit, bool every, bool add,
                             const ValueArray& sent) {
    MarkMap& layer = local ? *local : shared;
    const std::string& key = every ? model : placement;
    if (key.empty()) {
        return false;
    }
    if (add) {
        if (every && local && !FindModel(layer, model, bit).empty()) {
            return false;
        }
        auto& mark = layer[key];
        if ((mark.bits & bit) != 0) {
            return false;
        }
        // Copy the current settings when making an explicit override. A new placement
        // follows its model wherever their slider values agree.
        const Mark base = Resolve(shared, local, model, {});
        const bool inherited = local && (Resolve(shared, local, model, placement).bits & bit);
        const bool follows = !every && (base.bits & bit) && !inherited;
        if (local || (bit & (Glass | Mirror | NotGlass))) {
            mark.bits &= ~Conflicts(bit);
        }
        mark.bits |= bit;
        State(mark, ValuesOfKind(bit) & (inherited ? ~0u : ~ShineValues), sent,
              follows ? &base.values : nullptr);
        return true;
    }

    const auto remove = [&](const std::string& target) {
        const auto it = layer.find(target);
        if (target.empty() || it == layer.end() || !(it->second.bits & bit)) {
            return false;
        }
        Mark& mark = it->second;
        mark.bits &= ~bit;
        mark.stated &= ~ValuesOfKind(bit);
        for (u32 v = 0; v < Values; ++v) {
            if ((ValuesOfKind(bit) >> v & 1) != 0) {
                mark.values[v] = BbSettings::MarkDefaults[v];
            }
        }
        if (!mark.bits) {
            layer.erase(it);
        }
        return true;
    };
    // Keep other local placements when removing a local model. Shared removal
    // retains the original behavior of clearing the picked copy as well.
    bool removed = (!every || !local) && remove(placement);
    while (every && remove(FindModel(layer, model, bit))) {
        removed = true;
    }
    return removed;
}

u32 RtMeshMarks::EditValues(MarkMap& shared, MarkMap* local, const std::string& model,
                            const std::string& placement, u32 bit, bool every,
                            const ValueArray& sent) {
    const Mark current = Resolve(shared, local, model, placement);
    if ((current.bits & bit) == 0 || model.empty() || placement.empty()) {
        return 0;
    }
    u32 changed = 0;
    for (u32 v = 0; v < Values; ++v) {
        if ((ValuesOfKind(bit) >> v & 1) && Kept(v, sent[v]) != current.values[v]) {
            changed |= GroupOf(v);
        }
    }
    if (!changed) {
        return 0;
    }
    MarkMap& layer = local ? *local : shared;
    std::string key = FindModel(layer, model, bit);
    const auto own = layer.find(placement);
    u32 mine = own != layer.end() ? own->second.stated & changed : 0u;
    if (!every || (key.empty() && (!local || FindModel(shared, model, bit).empty()))) {
        mine = changed;
    }

    // In local mode a slider stores only the changed fields. Unedited settings,
    // including its direction override, continue to follow the shared mark.
    if (mine) {
        const Mark base = Resolve(shared, local, model, {});
        Mark& placed = layer[placement];
        placed.bits |= bit;
        if (local) {
            const auto it = shared.find(placement);
            const u32 inherited = it != shared.end() ? it->second.stated : 0u;
            const u32 supplied = Resolve(layer, nullptr, model, {}).stated;
            // Shared placement values come before the local model in the fallback order.
            ValueArray under = base.values;
            for (u32 v = 0; v < Values; ++v) {
                if (((inherited & ~supplied) >> v & 1) != 0) {
                    under[v] = it->second.values[v];
                }
            }
            State(placed, mine, sent, &under);
        } else {
            State(placed, mine, sent, key.empty() ? nullptr : &base.values);
        }
    }
    if (const u32 fields = changed & ~mine; fields != 0) {
        if (key.empty()) {
            key = model;
        }
        Mark& source = layer[key];
        source.bits |= bit;
        State(source, fields, sent, nullptr);
    }
    // Keep existing shared beam settings fixed when defaults change. The direction
    // override is optional and stays inherited until explicitly edited.
    if (!local) {
        Mark& base = layer[key.empty() ? placement : key];
        if (base.stated & ShineBaseValues) {
            base.stated |= ShineBaseValues;
        }
    }
    return changed;
}

void RtMeshMarks::WriteMarks(std::FILE* file, const MarkMap& marks, const ScopedMarks& scoped) {
    std::fprintf(file,
                 "# bbport mesh marks. One per line:\n"
                 "# <kind> at <vertex shader> <pixel shader> <triangles> <box in 5 cm steps>\n"
                 "# <kind> model <vertex shader> <pixel shader> <triangles> <vertices>\n"
                 "# hidden removes this placement or model from the picture and traced rays.\n"
                 "# tinted-window carries its sliders first: tinted-window <light> <diffusion> "
                 "[shine ...] <key>\n"
                 "# shine: the window's own light: shine <on 0|1> <intensity> <reach in m> <r g "
                 "b> <beam heading> <tilt down> <spread, degrees> <sides 1|2|4> [force-direction 0|1]\n"
                 "# point-light likewise: point-light <intensity> <reach in m> <r g b> <key>\n"
                 "# cloth: cloth <light through, 0-1> <sheen, 0-1> <key>\n"
                 "# A value written - is not stated: on an 'at' mark it is its model's, else the "
                 "default.\n"
                 "# (The lights placed at a clicked point are in rt_areas.txt.)\n");
    if (std::ranges::any_of(scoped, [](const auto& entry) { return !entry.second.empty(); })) {
        std::fputs("# area <map number> time <light set> <mark> applies only in that area and "
                   "light set. A dash inherits the previous value.\n",
                   file);
    }
    std::fputs("format 2\n", file);
    // Each value's digits after the point.
    static constexpr std::array<int, Values> Digits{2, 2, 0, 2, 1, 3, 3, 3, 1, 1,
                                                    1, 0, 0, 2, 2, 2, 2, 2, 2, 2};
    const auto write = [&](const Mark& mark, u32 first, u32 count) {
        for (u32 v = first; v < first + count; ++v) {
            if ((mark.stated >> v & 1) != 0) {
                std::fprintf(file, "%.*f ", Digits[v], mark.values[v]);
            } else {
                std::fputs("- ", file);
            }
        }
    };
    const auto write_layer = [&](const MarkMap& layer, const Scope* scope) {
        std::vector<const MarkMap::value_type*> sorted;
        sorted.reserve(layer.size());
        for (const auto& entry : layer) {
            sorted.push_back(&entry);
        }
        std::ranges::sort(sorted, {}, [](const auto* entry) -> const auto& { return entry->first; });
        for (const auto* entry : sorted) {
            const auto& [key, mark] = *entry;
            for (const auto& kind : Kinds) {
                if ((mark.bits & kind.bit) == 0) {
                    continue;
                }
                if (scope != nullptr) {
                    std::fprintf(file, "area %u time %d ", scope->first, scope->second);
                }
                std::fprintf(file, "%s ", kind.name);
                if (kind.bit == TintedWindow) {
                    write(mark, BbSettings::MarkWindowLight, 2);
                    if ((mark.stated & ShineValues) != 0) {
                        std::fputs("shine ", file);
                        write(mark, BbSettings::ShineOn, 10);
                        if ((mark.stated & ShineDirectionOverride) != 0) {
                            std::fputs("force-direction ", file);
                            write(mark, BbSettings::ShineForceDirection, 1);
                        }
                    }
                } else if (kind.bit == PointLight) {
                    write(mark, BbSettings::MarkPointIntensity, 5);
                } else if (kind.bit == Cloth) {
                    write(mark, BbSettings::MarkClothThrough, 2);
                }
                std::fprintf(file, "%s\n", key.c_str());
            }
        }
    };
    write_layer(marks, nullptr);
    for (const auto& [scope, layer] : scoped) {
        write_layer(layer, &scope);
    }
}

int RtMeshMarks::FollowModels(MarkMap& marks) {
    int followed = 0;
    for (auto& [key, mark] : marks) {
        unsigned shader = 0, pixel_shader = 0, triangles = 0;
        if (std::sscanf(key.c_str(), "at %x %x %u", &shader, &pixel_shader, &triangles) != 3) {
            continue;
        }
        for (const u32 bit : {TintedWindow, PointLight}) {
            if ((mark.bits & bit) == 0) {
                continue;
            }
            // Its model's mark: the same shaders and triangles, else the same model under
            // another vertex shader.
            const Mark* model = nullptr;
            bool same = false;
            for (const auto& [other, m] : marks) {
                unsigned vs = 0, ps = 0, tris = 0, vertices = 0;
                if ((m.bits & bit) != 0 && !same &&
                    std::sscanf(other.c_str(), "model %x %x %u %u", &vs, &ps, &tris,
                                &vertices) == 4 &&
                    ps == pixel_shader && tris == triangles) {
                    model = &m;
                    same = vs == shader;
                }
            }
            if (model == nullptr) {
                continue;
            }
            const u32 before = mark.stated;
            const ValueArray own = mark.values;
            State(mark, ValuesOfKind(bit), own, &model->values);
            followed += mark.stated != before ? 1 : 0;
        }
    }
    return followed;
}

} // namespace Vulkan
