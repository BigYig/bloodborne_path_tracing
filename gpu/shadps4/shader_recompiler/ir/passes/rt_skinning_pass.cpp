// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: recognises blend-skinned vertex shaders for the RT geometry cache (docs/RT_SHADOWS.md,
// "Skinned characters traced live"). A character's vertex shader picks three or four bones per
// vertex: its bone indices are vertex inputs (a uvec4), each added to the model's base bone
// (model constants dword 20) and scaled into the palette, whose 3x4 rows are blended by
// normalised weights. A map piece reads one bone index per vertex, an instanced batch none (it
// reads the instance's record). The pass counts the distinct vertex input components that
// reach the offsets of the shader's x4 buffer loads (the matrix rows); two or more means blend
// skinning. Info::rt_skin_bones keeps the count; the runtime decides what it means for a draw.

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "shader_recompiler/ir/program.h"

namespace Shader::Optimization {

namespace {

/// The vertex input components (param * 4 + component) `value`'s expression is built from.
/// Composite extracts follow only the extracted element: the fetch builds each input as a
/// composite of its four components, and following all four would make a single-bone map
/// piece look like four bones.
/// `seen`: instructions already walked (offsets share their subexpressions).
void Inputs(const IR::Value& value, std::vector<u32>& out, std::vector<const IR::Inst*>& seen,
            int depth = 0) {
    if (depth > 24 || value.IsImmediate()) {
        return;
    }
    const IR::Inst* inst = value.TryInst();
    if (!inst || std::ranges::find(seen, inst) != seen.end()) {
        return;
    }
    seen.push_back(inst);
    switch (inst->GetOpcode()) {
    case IR::Opcode::GetAttribute: {
        const auto attribute = inst->Arg(0).Attribute();
        if (IR::IsParam(attribute) && inst->Arg(1).IsImmediate()) {
            const u32 slot = u32(attribute) - u32(IR::Attribute::Param0);
            const u32 component = slot * 4 + inst->Arg(1).U32();
            if (std::ranges::find(out, component) == out.end()) {
                out.push_back(component);
            }
        }
        return;
    }
    case IR::Opcode::CompositeExtractF32x4:
    case IR::Opcode::CompositeExtractU32x4: {
        if (!inst->Arg(1).IsImmediate()) {
            break;
        }
        u32 index = inst->Arg(1).U32();
        const IR::Inst* composite = inst->Arg(0).TryInst();
        // Through shuffles to the construct that holds the element.
        for (int hops = 0; composite && hops < 8; ++hops) {
            const auto op = composite->GetOpcode();
            if (op == IR::Opcode::CompositeConstructF32x4 ||
                op == IR::Opcode::CompositeConstructU32x4) {
                if (index < 4) {
                    Inputs(composite->Arg(index), out, seen, depth + 1);
                }
                return;
            }
            if ((op == IR::Opcode::CompositeShuffleF32x4 ||
                 op == IR::Opcode::CompositeShuffleU32x4) &&
                index < 4 && composite->Arg(2 + index).IsImmediate()) {
                const u32 pick = composite->Arg(2 + index).U32();
                composite = composite->Arg(pick < 4 ? 0 : 1).TryInst();
                index = pick % 4;
                continue;
            }
            break;
        }
        break;
    }
    // A buffer value (the model's base bone) is not a vertex input, and neither is its offset.
    case IR::Opcode::LoadBufferU32:
    case IR::Opcode::LoadBufferF32:
    case IR::Opcode::LoadBufferU32x2:
    case IR::Opcode::LoadBufferU32x3:
    case IR::Opcode::LoadBufferU32x4:
    case IR::Opcode::LoadBufferF32x2:
    case IR::Opcode::LoadBufferF32x3:
    case IR::Opcode::LoadBufferF32x4:
        return;
    default:
        break;
    }
    for (size_t arg = 0; arg < inst->NumArgs(); ++arg) {
        Inputs(inst->Arg(arg), out, seen, depth + 1);
    }
}

} // namespace

void RtSkinningPass(IR::Program& program) {
    auto& info = program.info;
    if (info.sw_stage != SwStage::Vertex || program.blocks.empty()) {
        return;
    }
    std::vector<u32> bones;
    std::vector<const IR::Inst*> seen;
    for (IR::Block* block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::LoadBufferF32x4 || !inst.Arg(0).IsImmediate()) {
                continue;
            }
            seen.clear();
            Inputs(inst.Arg(1), bones, seen);
        }
    }
    info.rt_skin_bones = u8(std::min<size_t>(bones.size(), 0xff));
    if (bones.size() >= 2) {
        std::string list;
        for (const u32 component : bones) {
            list += " v" + std::to_string(component / 4) + "xyzw"[component % 4];
        }
        std::printf("RT skin: vs %016llx blends %zu bones a vertex (inputs%s)\n",
                    (unsigned long long)info.pgm_hash, bones.size(), list.c_str());
    }
}

} // namespace Shader::Optimization
