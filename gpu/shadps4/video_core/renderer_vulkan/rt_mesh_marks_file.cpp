// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the mesh marks' file (rt_mesh_marks.txt) and the values a mark states.
#include "video_core/renderer_vulkan/rt_mesh_marks.h"

#include <algorithm>
#include <cstring>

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
    // In an older file a placed mesh states every value; a missing one is at its default.
    const bool whole = older && key.starts_with("at ");
    mark.stated = (mark.stated & ~fields) | (whole ? fields : read.stated);
    return &*kind;
}

void RtMeshMarks::WriteMarks(std::FILE* file, const MarkMap& marks) {
    std::fprintf(file,
                 "# bbport mesh marks. One per line:\n"
                 "# <kind> at <vertex shader> <pixel shader> <triangles> <box in 5 cm steps>\n"
                 "# <kind> model <vertex shader> <pixel shader> <triangles> <vertices>\n"
                 "# hidden removes this placement or model from the picture and traced rays.\n"
                 "# tinted-window carries its sliders first: tinted-window <light> <diffusion> "
                 "[shine ...] <key>\n"
                 "# shine: the window's own light: shine <on 0|1> <intensity> <reach in m> <r g "
                 "b> <beam heading> <tilt down> <spread, degrees> <sides 1|2|4>\n"
                 "# point-light likewise: point-light <intensity> <reach in m> <r g b> <key>\n"
                 "# cloth: cloth <light through, 0-1> <sheen, 0-1> <key>\n"
                 "# A value written - is not stated: on an 'at' mark it is its model's, else the "
                 "default.\n"
                 "# (The lights placed at a clicked point are in rt_areas.txt.)\n"
                 "format 2\n");
    // Each value's digits after the point.
    static constexpr std::array<int, Values> Digits{2, 2, 0, 2, 1, 3, 3, 3, 1,
                                                    1, 1, 0, 2, 2, 2, 2, 2, 2, 2};
    const auto write = [&](const Mark& mark, u32 first, u32 count) {
        for (u32 v = first; v < first + count; ++v) {
            if ((mark.stated >> v & 1) != 0) {
                std::fprintf(file, "%.*f ", Digits[v], mark.values[v]);
            } else {
                std::fputs("- ", file);
            }
        }
    };
    std::vector<std::pair<std::string, const Mark*>> sorted;
    for (const auto& [key, mark] : marks) {
        sorted.emplace_back(key, &mark);
    }
    std::ranges::sort(sorted, {}, [](const auto& pair) { return pair.first; });
    for (const auto& [key, mark] : sorted) {
        for (const auto& kind : Kinds) {
            if ((mark->bits & kind.bit) == 0) {
                continue;
            }
            std::fprintf(file, "%s ", kind.name);
            if (kind.bit == TintedWindow) {
                write(*mark, BbSettings::MarkWindowLight, 2);
                if ((mark->stated & ShineValues) != 0) {
                    std::fputs("shine ", file);
                    write(*mark, BbSettings::ShineOn, 10);
                }
            } else if (kind.bit == PointLight) {
                write(*mark, BbSettings::MarkPointIntensity, 5);
            } else if (kind.bit == Cloth) {
                write(*mark, BbSettings::MarkClothThrough, 2);
            }
            std::fprintf(file, "%s\n", key.c_str());
        }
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
