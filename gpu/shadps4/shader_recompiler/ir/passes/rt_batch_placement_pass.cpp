// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: recognises instanced map batches for the RT geometry capture (docs/RT_SHADOWS.md,
// "Palettes are per-frame packed lists"). The batch shape, shared by every known batch shader
// (vs 6a833138, 63220f67, ecbef4c7):
//   bone_base = LoadBufferF32 #R, (InstanceId * A + B)      - the per-instance record
//   row       = LoadBufferF32x4 #M, f(bone_base, bone attr) - the instance's matrices
// Fills Info::rt_batch with R, M and the record's byte stride and offset. The capture then keys
// each instance by the matrices it reads (RtInstancePlacements in vk_rasterizer.cpp), not by a
// whole-draw key that changes with the per-frame palette and would mark the batch as animated.
// The shape alone does not admit a shader to static capture: instanced crowds read records and
// matrices the same way, with animated matrices, and capturing them as static freezes their
// shadows. The runtime uses rt_batch only for shaders known to be static (`proven_batch`);
// this pass's "RT batch:" log lists the candidates. Buffer offsets here are dword indices
// (EmitLoadBufferB32xN).

#include <cstdio>
#include <optional>
#include <vector>

#include "shader_recompiler/ir/program.h"

namespace Shader::Optimization {

namespace {

/// value = InstanceId * mul + add, immediates folded. Nullopt: anything else contributes.
struct Affine {
    u64 mul = 0, add = 0;
    bool uses_id = false;
};

std::optional<Affine> Evaluate(const IR::Value& value, int depth = 0) {
    if (depth > 12) {
        return std::nullopt;
    }
    if (value.IsImmediate()) {
        if (value.Type() != IR::Type::U32) {
            return std::nullopt;
        }
        return Affine{0, value.U32(), false};
    }
    const IR::Inst* inst = value.TryInst();
    if (!inst) {
        return std::nullopt;
    }
    switch (inst->GetOpcode()) {
    case IR::Opcode::GetAttributeU32:
        if (inst->Arg(0).Attribute() == IR::Attribute::InstanceId) {
            return Affine{1, 0, true};
        }
        return std::nullopt;
    case IR::Opcode::IAdd32: {
        const auto a = Evaluate(inst->Arg(0), depth + 1);
        const auto b = Evaluate(inst->Arg(1), depth + 1);
        if (!a || !b || (a->uses_id && b->uses_id)) {
            return std::nullopt;
        }
        return Affine{a->mul + b->mul, a->add + b->add, a->uses_id || b->uses_id};
    }
    case IR::Opcode::IMul32: {
        const auto a = Evaluate(inst->Arg(0), depth + 1);
        const auto b = Evaluate(inst->Arg(1), depth + 1);
        if (!a || !b || (a->uses_id && b->uses_id)) {
            return std::nullopt;
        }
        const Affine& id_side = a->uses_id ? *a : *b;
        const Affine& constant = a->uses_id ? *b : *a;
        if (constant.mul) { // cannot happen with one id side; guarded anyway
            return std::nullopt;
        }
        return Affine{id_side.mul * constant.add, id_side.add * constant.add, id_side.uses_id};
    }
    case IR::Opcode::ShiftLeftLogical32: {
        const auto a = Evaluate(inst->Arg(0), depth + 1);
        if (!a || !inst->Arg(1).IsImmediate() || inst->Arg(1).U32() > 16) {
            return std::nullopt;
        }
        const u64 scale = u64(1) << inst->Arg(1).U32();
        return Affine{a->mul * scale, a->add * scale, a->uses_id};
    }
    default:
        return std::nullopt;
    }
}

/// Does `value`'s expression read `record`'s result? Bounded walk through the arithmetic,
/// casts and composites between a matrix load's offset and the record load (the frontend
/// round-trips the loaded float through a composite shuffle and a bitcast).
bool Reaches(const IR::Value& value, const IR::Inst* record, int depth = 0) {
    if (depth > 16 || value.IsImmediate()) {
        return false;
    }
    const IR::Inst* inst = value.TryInst();
    if (!inst) {
        return false;
    }
    if (inst == record) {
        return true;
    }
    switch (inst->GetOpcode()) {
    case IR::Opcode::IAdd32:
    case IR::Opcode::IMul32:
    case IR::Opcode::ShiftLeftLogical32:
    case IR::Opcode::BitCastU32F32:
    case IR::Opcode::BitCastF32U32:
    case IR::Opcode::ConvertU32F32:
    case IR::Opcode::ConvertF32U32:
    case IR::Opcode::CompositeConstructF32x4:
    case IR::Opcode::CompositeExtractF32x4:
    case IR::Opcode::CompositeShuffleF32x4:
        for (size_t arg = 0; arg < inst->NumArgs(); ++arg) {
            if (Reaches(inst->Arg(arg), record, depth + 1)) {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

} // namespace

void RtBatchPlacementPass(IR::Program& program) {
    auto& info = program.info;
    if (info.sw_stage != SwStage::Vertex || program.blocks.empty()) {
        return;
    }
    // Record candidates: single-dword buffer loads at an offset affine in the instance id.
    // A batch reads several record fields (some are per-instance UV data); only the field whose
    // value feeds the matrix-load offsets is the bone base.
    struct Candidate {
        const IR::Inst* load;
        u32 buffer;
        Affine offset;
    };
    std::vector<Candidate> records;
    std::vector<const IR::Inst*> matrix_loads;
    for (IR::Block* block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            const auto op = inst.GetOpcode();
            if (op == IR::Opcode::LoadBufferF32 && inst.Arg(0).IsImmediate()) {
                if (const auto offset = Evaluate(inst.Arg(1)); offset && offset->uses_id &&
                                                              offset->mul && records.size() < 8) {
                    records.push_back({&inst, inst.Arg(0).U32(), *offset});
                }
            } else if (op == IR::Opcode::LoadBufferF32x4 && inst.Arg(0).IsImmediate()) {
                // A matrix load's offset is not affine in the id (it needs the record value).
                if (const auto offset = Evaluate(inst.Arg(1)); !offset) {
                    matrix_loads.push_back(&inst);
                }
            }
        }
    }
    for (const Candidate& record : records) {
        u32 matrix_buffer = ~0u;
        u32 rows = 0;
        bool ambiguous = false;
        for (const IR::Inst* load : matrix_loads) {
            if (!Reaches(load->Arg(1), record.load)) {
                continue;
            }
            const u32 buffer = load->Arg(0).U32();
            if (matrix_buffer == ~0u) {
                matrix_buffer = buffer;
            } else if (matrix_buffer != buffer) {
                ambiguous = true;
            }
            ++rows;
        }
        // A 3x4 matrix is at least two x4 row loads; one reader is per-instance data, not a
        // palette. The record and matrix buffers differing keeps a self-referential layout out.
        if (ambiguous || rows < 2 || matrix_buffer == record.buffer || matrix_buffer > 0xff ||
            record.buffer > 0xff) {
            continue;
        }
        info.rt_batch.valid = true;
        info.rt_batch.record_buffer = u8(record.buffer);
        info.rt_batch.matrix_buffer = u8(matrix_buffer);
        info.rt_batch.record_stride = u32(record.offset.mul * 4);
        info.rt_batch.record_offset = u32(record.offset.add * 4);
        std::printf("RT batch: vs %016llx records buffer %u (stride %u, bone base at +%u), "
                    "matrices buffer %u (%u row loads)\n",
                    (unsigned long long)info.pgm_hash, record.buffer,
                    info.rt_batch.record_stride, info.rt_batch.record_offset, matrix_buffer,
                    rows);
        return;
    }
    // Known batch shaders. If the pass stops recognising one, its batches fall back to a
    // whole-draw key that changes every frame, so warn.
    static constexpr u32 known[] = {0x6a833138u, 0x63220f67u, 0xecbef4c7u};
    for (const u32 hash : known) {
        if (u32(info.pgm_hash) == hash) {
            std::printf("RT batch: vs %016llx is a KNOWN batch shader the pass no longer "
                        "recognises - its batches will churn and condemn\n",
                        (unsigned long long)info.pgm_hash);
        }
    }
}

} // namespace Shader::Optimization
