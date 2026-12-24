// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's tiled light shaders, recognised for path tracing (docs/RT_SHADOWS.md,
// "Path tracing", "Path-traced specular"). Bloodborne's tiled light pass draws one quad per
// screen tile with a pixel shader for n lights, 16 floats per light in one constant buffer:
// view position (0..2), k = 1/radius^2 (3), diffuse colour (4..6), specular exponent (7),
// specular colour (8..10). Every variant forms the light vector as
//   L = FPAdd(-P, BitCast(ReadConstBuffer(handle, 16i + c)))   c = 0, 1, 2
// with P the pixel's view position, light 0 in the entry block. This pass recognises that and
// records the light buffer, the light count and the shader's lobe family in the shader info
// (the rasterizer collects the light records from the buffer as the pass is drawn; RtBounce
// path-traces them). The shader's code is not touched. Other shaders are left alone.

#include <array>
#include <bit>
#include <cstdio>
#include <map>
#include <optional>
#include <vector>

#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader::Optimization {

namespace {

constexpr u32 FloatsPerLight = 16;
constexpr u32 MaxLights = 16;
constexpr std::array<u32, 6> ColourDwords{4, 5, 6, 8, 9, 10};

using Loads = std::map<u32, std::vector<IR::Inst*>>; ///< dword -> its ReadConstBuffer loads

/// The light-vector component formed from `load`: FPAdd(other, BitCast(load)). Returns the
/// FPAdd and its other operand (-P).
std::optional<std::pair<IR::Inst*, IR::Value>> LightVector(IR::Inst* load) {
    for (const IR::Use& use : load->Uses()) {
        IR::Inst* cast = use.user;
        if (cast->GetOpcode() != IR::Opcode::BitCastF32U32) {
            continue;
        }
        for (const IR::Use& cast_use : cast->Uses()) {
            IR::Inst* add = cast_use.user;
            if (add->GetOpcode() == IR::Opcode::FPAdd32) {
                return std::make_pair(add, add->Arg(cast_use.operand == 0 ? 1 : 0));
            }
        }
    }
    return std::nullopt;
}

} // namespace

void RtLampPass(IR::Program& program) {
    auto& info = program.info;
    if (info.sw_stage != SwStage::Fragment || program.blocks.empty()) {
        return;
    }
    std::map<u32, Loads> buffers;
    for (IR::Block* block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::ReadConstBuffer && inst.Arg(0).IsImmediate() &&
                inst.Arg(1).IsImmediate()) {
                buffers[inst.Arg(0).U32()][inst.Arg(1).U32()].push_back(&inst);
            }
        }
    }
    IR::Block* const entry = program.blocks.front();
    for (auto& [handle, loads] : buffers) {
        // Lights in a row whose position, k and colours are all read.
        u32 lights = 0;
        while (lights < MaxLights) {
            const u32 base = lights * FloatsPerLight;
            bool complete = loads.contains(base + 3);
            for (u32 c = 0; c < 3; ++c) {
                complete &= loads.contains(base + c);
            }
            for (const u32 d : ColourDwords) {
                complete &= loads.contains(base + d);
            }
            if (!complete) {
                break;
            }
            ++lights;
        }
        if (lights == 0) {
            continue;
        }
        // Light 0's light vector in the entry block gives the pixel's view position.
        std::array<IR::Inst*, 3> adds{};
        std::array<IR::Value, 3> negated{};
        bool found = true;
        for (u32 c = 0; c < 3 && found; ++c) {
            found = false;
            for (IR::Inst* load : loads[c]) {
                if (const auto lv = LightVector(load); lv && lv->first->GetParent() == entry) {
                    adds[c] = lv->first;
                    negated[c] = lv->second;
                    found = true;
                    break;
                }
            }
        }
        // Every other light must form its light vector the same way.
        for (u32 i = 1; i < lights && found; ++i) {
            for (u32 c = 0; c < 3 && found; ++c) {
                found = false;
                for (IR::Inst* load : loads[i * FloatsPerLight + c]) {
                    found |= LightVector(load).has_value();
                }
            }
        }
        // A position has three different components (texture coordinate offsets added to one
        // coordinate twice are not one).
        if (!found || negated[0] == negated[1] || negated[1] == negated[2] ||
            negated[0] == negated[2]) {
            continue;
        }
        // Insert after the last of the three light-vector components.
        std::map<const IR::Inst*, size_t> position;
        auto last = entry->end();
        size_t index = 0;
        for (auto it = entry->begin(); it != entry->end(); ++it, ++index) {
            position[&*it] = index;
            if (&*it == adds[0] || &*it == adds[1] || &*it == adds[2]) {
                last = it;
            }
        }
        // The colours must be read only after the light vector: colours read in the entry block
        // before it mean this is not the light-pass pattern.
        const size_t insert_at = position[&*last];
        bool ordered = true;
        for (u32 i = 0; i < lights && ordered; ++i) {
            for (const u32 d : ColourDwords) {
                for (IR::Inst* load : loads[i * FloatsPerLight + d]) {
                    for (const IR::Use& use : load->Uses()) {
                        const auto p = position.find(use.user);
                        ordered &= p == position.end() || p->second > insert_at;
                    }
                }
            }
        }
        if (!ordered) {
            std::printf("RT lamps: ps %016llx not hooked (buffer %u: colours read before the "
                        "light vector)\n",
                        (unsigned long long)info.pgm_hash, handle);
            continue;
        }
        info.uses_rt_lamps = true;
        info.rt_lamp_buffer = handle;
        info.rt_lamp_lights = lights;
        // The light shader's family, for path-traced specular (docs/RT_SHADOWS.md,
        // "Path-traced specular"): family A raises the Phong term to 0.25 * the limited power
        // (a `0.25 * max(1, p')` multiply); family B uses the full power and has no such
        // multiply (its 0.25 appears only in the `p'/8 + 0.25` normalization, an add).
        const auto is_float = [](const IR::Value& v, float f) {
            if (!v.IsImmediate()) {
                return false;
            }
            if (v.Type() == IR::Type::F32) {
                return v.F32() == f;
            }
            return v.Type() == IR::Type::U32 && v.U32() == std::bit_cast<u32>(f);
        };
        bool quarter_power = false;
        for (IR::Block* block : program.blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() != IR::Opcode::FPMul32) {
                    continue;
                }
                for (u32 a = 0; a < 2 && !quarter_power; ++a) {
                    IR::Inst* max = inst.Arg(a ^ 1).TryInst();
                    if (!is_float(inst.Arg(a), 0.25f) || !max ||
                        max->GetOpcode() != IR::Opcode::FPMax32) {
                        continue;
                    }
                    quarter_power = is_float(max->Arg(0), 1.0f) || is_float(max->Arg(1), 1.0f);
                }
            }
        }
        info.rt_lamp_family_b = !quarter_power;
        std::printf("RT lamps: ps %016llx hooked, %u lights (buffer %u), family %s\n",
                    (unsigned long long)info.pgm_hash, lights, handle,
                    info.rt_lamp_family_b ? "B" : "A");
        return;
    }
}

} // namespace Shader::Optimization
