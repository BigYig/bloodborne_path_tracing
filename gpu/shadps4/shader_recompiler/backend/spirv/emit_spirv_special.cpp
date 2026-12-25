// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/ir/debug_print.h"
#include "shader_recompiler/ir/microinstruction.h"

#include <limits>

namespace Shader::Backend::SPIRV {

void EmitPrologue(EmitContext& ctx) {
    if (ctx.hw_stage == HwStage::Fragment) {
        ctx.DefineAmdPerVertexAttribs();
    }
    if (ctx.info.loads.Get(IR::Attribute::WorkgroupIndex)) {
        ctx.DefineWorkgroupIndex();
    }
    ctx.DefineBufferProperties();
}

void ConvertDepthMode(EmitContext& ctx) {
    const Id type{ctx.F32[1]};
    const Id position{ctx.OpLoad(ctx.F32[4], ctx.output_position)};
    const Id z{ctx.OpCompositeExtract(type, position, 2u)};
    const Id w{ctx.OpCompositeExtract(type, position, 3u)};
    const Id screen_depth{ctx.OpFMul(type, ctx.OpFAdd(type, z, w), ctx.Constant(type, 0.5f))};
    const Id vector{ctx.OpCompositeInsert(ctx.F32[4], screen_depth, position, 2u)};
    ctx.OpStore(ctx.output_position, vector);
}

void ConvertPositionToClipSpace(EmitContext& ctx) {
    ASSERT_MSG(!ctx.info.stores.GetAny(IR::Attribute::ViewportIndex),
               "Multi-viewport with shader clip space conversion not yet implemented.");

    const Id type{ctx.F32[1]};
    Id position{ctx.OpLoad(ctx.F32[4], ctx.output_position)};
    const Id x{ctx.OpCompositeExtract(type, position, 0u)};
    const Id y{ctx.OpCompositeExtract(type, position, 1u)};
    const Id z{ctx.OpCompositeExtract(type, position, 2u)};
    const Id w{ctx.OpCompositeExtract(type, position, 3u)};
    const Id xoffset_ptr{ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, type),
                                           ctx.push_data_block,
                                           ctx.ConstU32(PushData::XOffsetIndex))};
    const Id xoffset{ctx.OpLoad(type, xoffset_ptr)};
    const Id yoffset_ptr{ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, type),
                                           ctx.push_data_block,
                                           ctx.ConstU32(PushData::YOffsetIndex))};
    const Id yoffset{ctx.OpLoad(type, yoffset_ptr)};
    const Id xscale_ptr{ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, type),
                                          ctx.push_data_block,
                                          ctx.ConstU32(PushData::XScaleIndex))};
    const Id xscale{ctx.OpLoad(type, xscale_ptr)};
    const Id yscale_ptr{ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, type),
                                          ctx.push_data_block,
                                          ctx.ConstU32(PushData::YScaleIndex))};
    const Id yscale{ctx.OpLoad(type, yscale_ptr)};
    const Id vport_w =
        ctx.Constant(type, float(std::min<u32>(ctx.profile.max_viewport_width / 2, 8_KB)));
    const Id wnd_x = ctx.OpFAdd(type, ctx.OpFMul(type, x, xscale), xoffset);
    const Id ndc_x = ctx.OpFSub(type, ctx.OpFDiv(type, wnd_x, vport_w), ctx.Constant(type, 1.f));
    const Id vport_h =
        ctx.Constant(type, float(std::min<u32>(ctx.profile.max_viewport_height / 2, 8_KB)));
    const Id wnd_y = ctx.OpFAdd(type, ctx.OpFMul(type, y, yscale), yoffset);
    const Id ndc_y = ctx.OpFSub(type, ctx.OpFDiv(type, wnd_y, vport_h), ctx.Constant(type, 1.f));
    const Id vector{ctx.OpCompositeConstruct(ctx.F32[4], std::array<Id, 4>({ndc_x, ndc_y, z, w}))};
    ctx.OpStore(ctx.output_position, vector);
}

// RX6000: bounded ordinary StorageBuffers avoid raw GPU pointers for parameters/history.
// Atomic component stores handle duplicate indexed vertex invocations. The previous-frame
// half is read only after the native owner's frame barrier. Other GPUs retain the BDA path.
static Id EmitSsboHistory(EmitContext& ctx, Id position, Id store_base, Id load_base, Id slot,
                          Id do_store, Id do_load) {
    const Id scalar = ctx.U32[1], boolean = ctx.U1[1];
    const auto local_index = [&](Id base) {
        const Id global =
            ctx.OpUConvert(scalar, ctx.OpIAdd(ctx.U64, ctx.OpUConvert(ctx.U64, base), slot));
        const Id half = ctx.ConstU32(MotionVectors::PositionsPerHalf);
        const Id second = ctx.OpUGreaterThan(boolean, global, half);
        const Id local = ctx.OpSelect(scalar, second, ctx.OpISub(scalar, global, half), global);
        return std::pair{second, local};
    };
    const Id store_label = ctx.OpLabel(), store_merge = ctx.OpLabel();
    ctx.OpSelectionMerge(store_merge, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(do_store, store_label, store_merge);
    ctx.AddLabel(store_label);
    const auto [second_store, store_index] = local_index(store_base);
    const Id s0 = ctx.OpLabel(), s1 = ctx.OpLabel(), sj = ctx.OpLabel();
    ctx.OpSelectionMerge(sj, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(second_store, s1, s0);
    const Id pointer = ctx.TypePointer(spv::StorageClass::StorageBuffer, scalar);
    for (u32 half = 0; half < 2; ++half) {
        ctx.AddLabel(half ? s1 : s0);
        for (u32 component = 0; component < 4; ++component) {
            const Id address =
                ctx.OpAccessChain(pointer, ctx.motion_history_ssbo[half], ctx.u32_zero_value,
                                  store_index, ctx.ConstU32(component));
            const Id value =
                ctx.OpBitcast(scalar, ctx.OpCompositeExtract(ctx.F32[1], position, component));
            ctx.OpAtomicExchange(scalar, address, ctx.ConstU32(u32(spv::Scope::Device)),
                                 ctx.u32_zero_value, value);
        }
        ctx.OpBranch(sj);
    }
    ctx.AddLabel(sj);
    ctx.OpBranch(store_merge);
    ctx.AddLabel(store_merge);
    const Id load_label = ctx.OpLabel(), load_merge = ctx.OpLabel();
    ctx.OpSelectionMerge(load_merge, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(do_load, load_label, load_merge);
    ctx.AddLabel(load_label);
    const auto [second_load, load_index] = local_index(load_base);
    const Id l0 = ctx.OpLabel(), l1 = ctx.OpLabel(), lj = ctx.OpLabel();
    ctx.OpSelectionMerge(lj, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(second_load, l1, l0);
    std::array<Id, 2> loaded{};
    const Id vector_pointer = ctx.TypePointer(spv::StorageClass::StorageBuffer, ctx.U32[4]);
    for (u32 half = 0; half < 2; ++half) {
        ctx.AddLabel(half ? l1 : l0);
        const Id address = ctx.OpAccessChain(vector_pointer, ctx.motion_history_ssbo[half],
                                             ctx.u32_zero_value, load_index);
        loaded[half] = ctx.OpBitcast(ctx.F32[4], ctx.OpLoad(ctx.U32[4], address));
        ctx.OpBranch(lj);
    }
    ctx.AddLabel(lj);
    const Id value = ctx.OpPhi(ctx.F32[4], loaded[0], l0, loaded[1], l1);
    ctx.OpBranch(load_merge);
    ctx.AddLabel(load_merge);
    return ctx.OpPhi(ctx.F32[4], position, store_merge, value, lj);
}

static void EmitVertexMotionSsbo(EmitContext& ctx) {
    const Id position = ctx.OpLoad(ctx.F32[4], ctx.output_position);
    const Id u32_type = ctx.U32[1], bool_type = ctx.U1[1];
    const auto wide = [&](Id v) { return ctx.OpUConvert(ctx.U64, v); };
    const Id param_ptr =
        ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, u32_type),
                          ctx.push_data_block, ctx.ConstU32(PushData::MotionParamIndex));
    const Id raw_index = ctx.OpBitwiseAnd(u32_type, ctx.OpLoad(u32_type, param_ptr),
                                         ctx.ConstU32(MotionVectors::ParamMask));
    const Id index = ctx.OpSelect(
        u32_type, ctx.OpULessThan(bool_type, raw_index, ctx.ConstU32(MotionVectors::ParamSlots)),
        raw_index, ctx.u32_zero_value);
    Id params, offsets;

    const Id pointer = ctx.TypePointer(spv::StorageClass::StorageBuffer, ctx.U32[4]);
    const Id record = ctx.OpIMul(u32_type, index, ctx.ConstU32(2u));
    params = ctx.OpLoad(
        ctx.U32[4], ctx.OpAccessChain(pointer, ctx.motion_params_ssbo, ctx.u32_zero_value, record));
    offsets = ctx.OpLoad(ctx.U32[4],
                         ctx.OpAccessChain(pointer, ctx.motion_params_ssbo, ctx.u32_zero_value,
                                           ctx.OpIAdd(u32_type, record, ctx.ConstU32(1u))));
    const auto field = [&](Id v, u32 i) { return ctx.OpCompositeExtract(u32_type, v, i); };
    const Id store_base = field(params, 0), load_base = field(params, 1);
    const Id vertices = field(params, 2), flags = field(params, 3);
    const Id vertex =
        ctx.OpISub(u32_type, ctx.OpLoad(u32_type, ctx.vertex_index), field(offsets, 0));
    const Id instance =
        ctx.OpISub(u32_type, ctx.OpLoad(u32_type, ctx.instance_id), field(offsets, 1));
    const Id in_range = ctx.OpLogicalAnd(bool_type, ctx.OpULessThan(bool_type, vertex, vertices),
                                         ctx.OpULessThan(bool_type, instance, field(offsets, 2)));
    const Id slot =
        ctx.OpIAdd(ctx.U64, wide(vertex), ctx.OpIMul(ctx.U64, wide(instance), wide(vertices)));
    const auto enabled = [&](u32 bit, Id base) {
        const Id flag = ctx.OpINotEqual(
            bool_type, ctx.OpBitwiseAnd(u32_type, flags, ctx.ConstU32(bit)), ctx.u32_zero_value);
        const Id nonzero = ctx.OpINotEqual(bool_type, base, ctx.u32_zero_value);
        const Id bounded =
            ctx.OpULessThan(bool_type, ctx.OpIAdd(ctx.U64, wide(base), slot),
                            ctx.Constant(ctx.U64, u64(MotionVectors::PositionSlots)));
        return ctx.OpLogicalAnd(bool_type, ctx.OpLogicalAnd(bool_type, in_range, flag),
                                ctx.OpLogicalAnd(bool_type, nonzero, bounded));
    };
    const Id do_store = enabled(MotionVectors::FlagStore, store_base);
    const Id do_load = enabled(MotionVectors::FlagLoad, load_base);
    Id previous = EmitSsboHistory(ctx, position, store_base, load_base, slot, do_store, do_load);
    const Id valid = ctx.OpSelect(ctx.F32[1], do_load, ctx.Constant(ctx.F32[1], 1.0f),
                                  ctx.Constant(ctx.F32[1], 0.0f));
    previous = ctx.OpCompositeInsert(ctx.F32[4], valid, previous, 2u);
    ctx.OpStore(ctx.motion_out_cur, position);
    ctx.OpStore(ctx.motion_out_prev, previous);
}

static void EmitVertexMotion(EmitContext& ctx) {
    if (MotionVectors::storage_buffers)
        return EmitVertexMotionSsbo(ctx);
    // Existing BDA path: parameters and history are addressed through GPU pointers.
    // RX 6000 uses bounded SSBO views above; keep BDA shader generation unchanged.
    // Disabled history loads/stores are skipped by the branches below.
    // Duplicate invocations can target the same slot; SSBO uses atomic stores above.
    const Id u32_type = ctx.U32[1];
    const Id position = ctx.OpLoad(ctx.F32[4], ctx.output_position);
    const Id param_ptr = ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, u32_type),
                                           ctx.push_data_block,
                                           ctx.ConstU32(PushData::MotionParamIndex));
    const Id param_index = ctx.OpBitwiseAnd(u32_type, ctx.OpLoad(u32_type, param_ptr),
                                            ctx.ConstU32(MotionVectors::ParamMask));
    // bbport: the buffer addresses are specialization constants (MotionVectors::ParamsSpecId),
    // not literals: the session's addresses no longer end up in the cached SPIR-V.
    const Id params_base = ctx.SpecConstant(ctx.U64, MotionVectors::ParamsSpecDefault);
    ctx.Decorate(params_base, spv::Decoration::SpecId, MotionVectors::ParamsSpecId);
    const Id positions_base = ctx.SpecConstant(ctx.U64, MotionVectors::PositionsSpecDefault);
    ctx.Decorate(positions_base, spv::Decoration::SpecId, MotionVectors::PositionsSpecId);
    const auto address = [&](Id base, Id index, u32 stride) {
        return ctx.OpIAdd(ctx.U64, base,
                          ctx.OpIMul(ctx.U64, ctx.OpUConvert(ctx.U64, index),
                                     ctx.Constant(ctx.U64, u64(stride))));
    };
    const Id u32x4_ptr = ctx.TypePointer(spv::StorageClass::PhysicalStorageBuffer, ctx.U32[4]);
    const Id f32x4_ptr = ctx.TypePointer(spv::StorageClass::PhysicalStorageBuffer, ctx.F32[4]);
    const Id params = ctx.OpLoad(
        ctx.U32[4],
        ctx.OpConvertUToPtr(u32x4_ptr, address(params_base, param_index, 32)),
        spv::MemoryAccessMask::Aligned, 16u);
    const Id store_base = ctx.OpCompositeExtract(u32_type, params, 0u);
    const Id load_base = ctx.OpCompositeExtract(u32_type, params, 1u);
    const Id vertices = ctx.OpCompositeExtract(u32_type, params, 2u);
    const Id flags = ctx.OpCompositeExtract(u32_type, params, 3u);
    const Id offsets = ctx.OpLoad(
        ctx.U32[4], ctx.OpConvertUToPtr(u32x4_ptr,
            address(ctx.OpIAdd(ctx.U64, params_base, ctx.Constant(ctx.U64, u64{16})),
                    param_index, 32)),
        spv::MemoryAccessMask::Aligned, 16u);
    const Id first_vertex = ctx.OpCompositeExtract(u32_type, offsets, 0u);
    const Id first_instance = ctx.OpCompositeExtract(u32_type, offsets, 1u);
    const Id instances = ctx.OpCompositeExtract(u32_type, offsets, 2u);
    const Id vertex = ctx.OpISub(u32_type, ctx.OpLoad(u32_type, ctx.vertex_index), first_vertex);
    const Id instance = ctx.OpISub(u32_type, ctx.OpLoad(u32_type, ctx.instance_id), first_instance);
    const Id bool_type = ctx.U1[1];
    const Id in_range = ctx.OpLogicalAnd(bool_type, ctx.OpULessThan(bool_type, vertex, vertices),
                                         ctx.OpULessThan(bool_type, instance, instances));
    const Id slot = ctx.OpIAdd(u32_type, vertex, ctx.OpIMul(u32_type, instance, vertices));
    const auto flag = [&](u32 bit) {
        return ctx.OpLogicalAnd(
            bool_type, in_range,
            ctx.OpINotEqual(bool_type, ctx.OpBitwiseAnd(u32_type, flags, ctx.ConstU32(bit)),
                            ctx.u32_zero_value));
    };
    const Id do_store = flag(MotionVectors::FlagStore);
    const Id do_load = flag(MotionVectors::FlagLoad);
    const Id store_label = ctx.OpLabel();
    const Id store_merge = ctx.OpLabel();
    ctx.OpSelectionMerge(store_merge, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(do_store, store_label, store_merge);
    ctx.AddLabel(store_label);
    const Id store_address = address(positions_base, ctx.OpIAdd(u32_type, store_base, slot), 16);
    ctx.OpStore(ctx.OpConvertUToPtr(f32x4_ptr, store_address), position,
                spv::MemoryAccessMask::Aligned, 16u);
    ctx.OpBranch(store_merge);
    ctx.AddLabel(store_merge);

    const Id load_label = ctx.OpLabel();
    const Id load_merge = ctx.OpLabel();
    ctx.OpSelectionMerge(load_merge, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(do_load, load_label, load_merge);
    ctx.AddLabel(load_label);
    const Id loaded = ctx.OpLoad(
        ctx.F32[4], ctx.OpConvertUToPtr(f32x4_ptr, address(positions_base,
            ctx.OpIAdd(u32_type, load_base, slot), 16)), spv::MemoryAccessMask::Aligned, 16u);
    ctx.OpBranch(load_merge);
    ctx.AddLabel(load_merge);
    Id previous = ctx.OpPhi(ctx.F32[4], position, store_merge, loaded, load_label);
    const Id valid = ctx.OpSelect(ctx.F32[1], do_load, ctx.Constant(ctx.F32[1], 1.0f),
                                  ctx.Constant(ctx.F32[1], 0.0f));
    previous = ctx.OpCompositeInsert(ctx.F32[4], valid, previous, 2u);
    ctx.OpStore(ctx.motion_out_cur, position);
    ctx.OpStore(ctx.motion_out_prev, previous);
}

// bbport: RT geometry capture (runtime_info.h, RtCapture). Stores this vertex's guest clip
// position (before the depth-mode and clip-space conversions) for the host to build
// acceleration structures from. Draws without an RT parameter index branch around everything.
static void EmitVertexRtCapture(EmitContext& ctx) {
    const Id u32_type = ctx.U32[1];
    const Id bool_type = ctx.U1[1];
    const Id param_ptr = ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, u32_type),
                                           ctx.push_data_block,
                                           ctx.ConstU32(PushData::MotionParamIndex));
    const Id param_index = ctx.OpShiftRightLogical(u32_type, ctx.OpLoad(u32_type, param_ptr),
                                                   ctx.ConstU32(RtCapture::ParamShift));
    const auto address = [&](u64 base, Id index, u32 stride) {
        return ctx.OpIAdd(ctx.U64, ctx.Constant(ctx.U64, base),
                          ctx.OpIMul(ctx.U64, ctx.OpUConvert(ctx.U64, index),
                                     ctx.Constant(ctx.U64, u64(stride))));
    };
    const Id active = ctx.OpINotEqual(bool_type, param_index, ctx.u32_zero_value);
    const Id active_label = ctx.OpLabel();
    const Id outer_merge = ctx.OpLabel();
    ctx.OpSelectionMerge(outer_merge, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(active, active_label, outer_merge);
    ctx.AddLabel(active_label);
    const Id u32x4_ptr = ctx.TypePointer(spv::StorageClass::PhysicalStorageBuffer, ctx.U32[4]);
    const Id f32x4_ptr = ctx.TypePointer(spv::StorageClass::PhysicalStorageBuffer, ctx.F32[4]);
    const Id params = ctx.OpLoad(
        ctx.U32[4], ctx.OpConvertUToPtr(u32x4_ptr, address(RtCapture::params_address, param_index, 32)),
        spv::MemoryAccessMask::Aligned, 16u);
    const Id offsets = ctx.OpLoad(
        ctx.U32[4], ctx.OpConvertUToPtr(u32x4_ptr,
            address(RtCapture::params_address + 16, param_index, 32)),
        spv::MemoryAccessMask::Aligned, 16u);
    const Id store_base = ctx.OpCompositeExtract(u32_type, params, 0u);
    const Id vertices = ctx.OpCompositeExtract(u32_type, params, 1u);
    const Id instances = ctx.OpCompositeExtract(u32_type, params, 2u);
    const Id first_vertex = ctx.OpCompositeExtract(u32_type, offsets, 0u);
    const Id first_instance = ctx.OpCompositeExtract(u32_type, offsets, 1u);
    const Id vertex = ctx.OpISub(u32_type, ctx.OpLoad(u32_type, ctx.vertex_index), first_vertex);
    const Id instance = ctx.OpISub(u32_type, ctx.OpLoad(u32_type, ctx.instance_id), first_instance);
    const Id in_range = ctx.OpLogicalAnd(bool_type, ctx.OpULessThan(bool_type, vertex, vertices),
                                         ctx.OpULessThan(bool_type, instance, instances));
    const Id store_label = ctx.OpLabel();
    const Id inner_merge = ctx.OpLabel();
    ctx.OpSelectionMerge(inner_merge, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(in_range, store_label, inner_merge);
    ctx.AddLabel(store_label);
    const Id slot = ctx.OpIAdd(u32_type, vertex, ctx.OpIMul(u32_type, instance, vertices));
    // Repeated indices write identical values, so plain stores are enough.
    const Id position = ctx.OpLoad(ctx.F32[4], ctx.output_position);
    ctx.OpStore(ctx.OpConvertUToPtr(f32x4_ptr, address(RtCapture::positions_address,
                                                       ctx.OpIAdd(u32_type, store_base, slot), 16)),
                position, spv::MemoryAccessMask::Aligned, 16u);
    // Alpha-tested and textured draws: up to four outputs, chosen per draw.
    if (RtCapture::attributes_address != 0) {
        const Id attr_base = ctx.OpCompositeExtract(u32_type, offsets, 2u);
        const Id attr_select = ctx.OpCompositeExtract(u32_type, offsets, 3u);
        const Id attr_extra = ctx.OpCompositeExtract(u32_type, params, 3u);
        const Id attr_slot = ctx.OpIAdd(u32_type, attr_base, slot);
        for (u32 i = 0; i < IR::NumParams; ++i) {
            const auto& output = ctx.output_params[i];
            if (!Sirit::ValidId(output.id) || output.num_components != 4 || output.is_integer) {
                continue;
            }
            for (u32 which = 0; which < 4; ++which) {
                const Id wanted = ctx.OpBitwiseAnd(
                    u32_type,
                    ctx.OpShiftRightLogical(u32_type, which < 2 ? attr_select : attr_extra,
                                            ctx.ConstU32(8 * (which & 1))),
                    ctx.ConstU32(0xffu));
                const Id store = ctx.OpLogicalAnd(
                    bool_type,
                    ctx.OpINotEqual(bool_type,
                                    ctx.OpBitwiseAnd(u32_type, attr_select,
                                                     ctx.ConstU32(RtCapture::AttributeEnable)),
                                    ctx.u32_zero_value),
                    ctx.OpIEqual(bool_type, wanted, ctx.ConstU32(i)));
                const Id attr_label = ctx.OpLabel();
                const Id attr_merge = ctx.OpLabel();
                ctx.OpSelectionMerge(attr_merge, spv::SelectionControlMask::MaskNone);
                ctx.OpBranchConditional(store, attr_label, attr_merge);
                ctx.AddLabel(attr_label);
                const Id value = ctx.OpLoad(ctx.F32[4], output.id);
                const Id target = ctx.OpIAdd(
                    ctx.U64, address(RtCapture::attributes_address, attr_slot, 64),
                    ctx.Constant(ctx.U64, u64(16 * which)));
                ctx.OpStore(ctx.OpConvertUToPtr(f32x4_ptr, target), value,
                            spv::MemoryAccessMask::Aligned, 16u);
                ctx.OpBranch(attr_merge);
                ctx.AddLabel(attr_merge);
            }
        }
    }
    ctx.OpBranch(inner_merge);
    ctx.AddLabel(inner_merge);
    ctx.OpBranch(outer_merge);
    ctx.AddLabel(outer_merge);
}

// Screen-space motion (previous minus current, pixels) through the viewport scale; z = valid.
static void EmitFragmentMotion(EmitContext& ctx) {
    const Id f32_type = ctx.F32[1];
    const Id current = ctx.OpLoad(ctx.F32[4], ctx.motion_in_cur);
    const Id previous = ctx.OpLoad(ctx.F32[4], ctx.motion_in_prev);
    const auto push = [&](u32 index) {
        return ctx.OpLoad(f32_type, ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant,
                                                                 f32_type),
                                                 ctx.push_data_block, ctx.ConstU32(index)));
    };
    const Id xscale = push(PushData::XScaleIndex);
    const Id yscale = push(PushData::YScaleIndex);
    const auto ndc = [&](Id clip, u32 component) {
        return ctx.OpFDiv(f32_type, ctx.OpCompositeExtract(f32_type, clip, component),
                          ctx.OpCompositeExtract(f32_type, clip, 3u));
    };
    const Id dx = ctx.OpFMul(f32_type, ctx.OpFSub(f32_type, ndc(previous, 0u), ndc(current, 0u)), xscale);
    const Id dy = ctx.OpFMul(f32_type, ctx.OpFSub(f32_type, ndc(previous, 1u), ndc(current, 1u)), yscale);
    const Id zero = ctx.Constant(f32_type, 0.0f);
    const Id epsilon = ctx.Constant(f32_type, 1e-5f);
    const Id front = ctx.OpLogicalAnd(ctx.U1[1],
        ctx.OpFOrdGreaterThan(ctx.U1[1], ctx.OpCompositeExtract(f32_type, previous, 3u), epsilon),
        ctx.OpFOrdGreaterThan(ctx.U1[1], ctx.OpCompositeExtract(f32_type, current, 3u), epsilon));
    const Id valid = ctx.OpSelect(f32_type, front,
                                  ctx.OpCompositeExtract(f32_type, previous, 2u), zero);
    // Uninstrumented draws can overwrite the final scene depth after this pixel was
    // written. Preserve depth so the compose pass can reject an occluded vector.
    const Id depth = ctx.OpCompositeExtract(f32_type,
                                            ctx.OpLoad(ctx.F32[4], ctx.frag_coord), 2u);
    ctx.OpStore(ctx.motion_frag_out,
                ctx.OpCompositeConstruct(ctx.F32[4], std::array<Id, 4>{
                    ctx.OpSelect(f32_type, front, dx, zero),
                    ctx.OpSelect(f32_type, front, dy, zero), valid, depth}));
}

// bbport: the epilogue of the particle pixel shaders (runtime_info.h, ParticleLight). The draw's
// mode says what happens to the sprite; mode 0 (as the game draws it) branches around everything. The stages, in order:
//   Locate       where the fragment lies in the light volume (from its depth)
//   Probe        the fragment at the smoke probe's pixel reports what is drawn there
//   Splat        mist feeds the fog's presence, relit smoke its own fog channel
//   RelitFactor  the light on a lit sprite: the fog's froxels, the light volume elsewhere
//   HiddenShare  mist the fog replaces is left out of the picture
//   DebugColour  the debug view's flat colours
//   Write        the colour outputs
namespace {

class ParticleEpilogue {
public:
    explicit ParticleEpilogue(EmitContext& context) : ctx{context} {
        u32_type = ctx.U32[1];
        f32_type = ctx.F32[1];
        vec3_type = ctx.F32[3];
        vec4_type = ctx.F32[4];
        bool_type = ctx.U1[1];
        u32_ptr = ctx.TypePointer(spv::StorageClass::PhysicalStorageBuffer, u32_type);
        u32x4_ptr = ctx.TypePointer(spv::StorageClass::PhysicalStorageBuffer, ctx.U32[4]);
        f32x4_ptr = ctx.TypePointer(spv::StorageClass::PhysicalStorageBuffer, vec4_type);
        zero = ctx.Constant(f32_type, 0.0f);
        half = ctx.Constant(f32_type, 0.5f);
        one = ctx.Constant(f32_type, 1.0f);
        two = ctx.Constant(f32_type, 2.0f);
        device_scope = ctx.ConstU32(static_cast<u32>(spv::Scope::Device));
    }

    void Emit() {
        const Id param_ptr =
            ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, u32_type),
                              ctx.push_data_block, ctx.ConstU32(PushData::MotionParamIndex));
        const Id param = ctx.OpLoad(u32_type, param_ptr);
        mode = ctx.OpBitwiseAnd(u32_type, param, ctx.ConstU32(ParticleLight::ModeMask));
        if (ctx.runtime_info.hw.fs.particle_light == ParticleLight::PaneShader) {
            EmitPane();
            return;
        }
        slot = ctx.OpBitwiseAnd(
            u32_type,
            ctx.OpShiftRightLogical(u32_type, param, ctx.ConstU32(ParticleLight::SlotShift)),
            ctx.ConstU32(ParticleLight::SlotMask));
        if (ctx.runtime_info.hw.fs.particle_light == ParticleLight::OverlayShader) {
            // Only publish the texture bit for a visible, non-black part of the additive
            // image. Keep the game's colour and the sprite light picker's last sample intact.
            When(Has(ParticleLight::ModeProbe), [&] {
                const Id pos = ctx.OpLoad(vec4_type, ctx.frag_coord);
                for (u32 i = 0; i < 2; ++i) {
                    pixel[i] = ctx.OpConvertFToU(u32_type, X(pos, i));
                }
                const Id probe = Words(ParticleLight::ProbeOffset);
                When(AtProbe(probe), [&] {
                    if (const Id c = FirstColour(); Sirit::ValidId(c)) {
                        const Id peak = ctx.OpFMax(f32_type, X(c, 0),
                                                   ctx.OpFMax(f32_type, X(c, 1), X(c, 2)));
                        When(ctx.OpFOrdGreaterThan(bool_type, ctx.OpFMul(f32_type, peak, X(c, 3)),
                                                   zero), [&] { NoteProbeSlot(probe); });
                    }
                });
            });
            return;
        }
        When(ctx.OpINotEqual(bool_type, mode, ctx.u32_zero_value), [&] {
            if (ctx.runtime_info.hw.fs.particle_light == ParticleLight::IndirectShader) {
                EmitIndirect(param);
                return;
            }
            Locate();
            // The probe and the splat read the draw's colour: its first output, when that is
            // a float colour with alpha (every particle shader's is).
            if (const Id colour = FirstColour(); Sirit::ValidId(colour)) {
                Probe(param, colour);
                Splat(X(colour, 3));
            }
            WriteSprite();
        });
    }

private:
    void WriteSprite() {
        const Id factor = RelitFactor();
        const Id hidden = HiddenShare();
        const Id debug_colour = DebugColour();
        Write(factor, hidden, debug_colour);
    }

    void EmitIndirect(Id param) {
        if (const Id colour = FirstColour(); Sirit::ValidId(colour)) {
            // Only fragments that contribute to the original additive draw can report hits
            // or feed fog.
            const Id alpha = X(colour, 3);
            const Id peak =
                ctx.OpFMax(f32_type, X(colour, 0),
                           ctx.OpFMax(f32_type, X(colour, 1), X(colour, 2)));
            const Id visible = And(ctx.OpFOrdGreaterThan(bool_type, alpha, zero),
                                   ctx.OpFOrdGreaterThan(bool_type, peak, zero));
            When(visible, [&] {
                Locate();
                Probe(param, colour);
                Splat(alpha);
                MarkHintCell();
                WriteSprite();
            });
            When(Has(ParticleLight::ModeHideOutput), [&] {
                ctx.OpStore(ctx.frag_outputs[0].id, ctx.ConstantNull(vec4_type));
            });
        }
    }

    void MarkHintCell() {
        if (ParticleLight::hint_cells_address == 0) {
            return;
        }
        const Id valid =
            ctx.OpULessThan(bool_type, cell_index, ctx.ConstU32(ParticleLight::HintCellCount));
        When(And(Has(ParticleLight::ModeHintCells), And(inside_window, valid)), [&] {
            const Id index = ctx.OpShiftRightLogical(u32_type, cell_index, ctx.ConstU32(5u));
            const Id bit = ctx.OpShiftLeftLogical(
                u32_type, ctx.ConstU32(1u),
                ctx.OpBitwiseAnd(u32_type, cell_index, ctx.ConstU32(31u)));
            const Id word = Offset(ctx.Constant(ctx.U64, ParticleLight::hint_cells_address),
                                   index, 4);
            ctx.OpAtomicOr(u32_type, ctx.OpConvertUToPtr(u32_ptr, word), device_scope,
                           ctx.u32_zero_value, bit);
        });
    }

    void EmitPane() {
        const auto& output = ctx.frag_outputs[0];
        if (!Sirit::ValidId(output.id) || output.is_integer || output.num_components < 3 ||
            output.component_type.value != f32_type.value ||
            ctx.runtime_info.hw.fs.dual_source_blending) {
            return;
        }
        When(ctx.OpIEqual(bool_type, mode, ctx.ConstU32(ParticleLight::ModeRelit)), [&] {
            Locate();
            const Id volume = VolumeLight();
            const Id weight = X(volume, 3);
            const Id finite_limit = ctx.Constant(f32_type, std::numeric_limits<float>::max());
            Id valid = ctx.OpFOrdGreaterThan(bool_type, weight, zero);
            for (u32 i = 0; i < 4; ++i) {
                const Id magnitude = ctx.OpFAbs(f32_type, X(volume, i));
                valid = And(valid, ctx.OpFOrdLessThan(bool_type, magnitude, finite_limit));
            }
            When(valid, [&] {
                // Normalize by the sample weight and the pane's reference light. Raising
                // the divisor for bright samples limits the gain without shifting hue.
                const Id reference = ctx.OpFMul(
                    f32_type, ctx.Constant(f32_type, 0.12f),
                    ctx.OpFMax(f32_type, weight, ctx.Constant(f32_type, 1e-4f)));
                const Id peak = ctx.OpFMax(f32_type, X(volume, 0),
                                           ctx.OpFMax(f32_type, X(volume, 1), X(volume, 2)));
                const Id divisor = ctx.OpFMax(
                    f32_type, reference, ctx.OpFDiv(f32_type, peak, ctx.Constant(f32_type, 2.5f)));
                const Id lit = ctx.OpVectorTimesScalar(
                    vec3_type, Rgb(volume), ctx.OpFDiv(f32_type, one, divisor));
                const Id known = ctx.OpFClamp(
                    f32_type, ctx.OpFMul(f32_type, weight, ctx.Constant(f32_type, 4.0f)), zero, one);
                const Id type = ctx.F32[output.num_components];
                const Id colour = ctx.OpLoad(type, output.id);
                const Id factor = Mix(Vec3(one, one, one), lit, known);
                const Id rgb = ctx.OpFMul(vec3_type, Rgb(colour), factor);
                // Keep the game's alpha and all other fragment outputs.
                const Id relit = output.num_components == 4
                                     ? ctx.OpVectorShuffle(type, rgb, colour, 0u, 1u, 2u, 6u)
                                     : rgb;
                ctx.OpStore(output.id, relit);
            });
        });
    }

    // ---- Structured control flow. `block` is the block being emitted into; OpPhi needs it
    // to name the blocks its values come from.

    void Begin(Id label) {
        ctx.AddLabel(label);
        block = label;
    }

    /// if (condition) { then(); }
    template <typename Then>
    void When(Id condition, Then&& then) {
        const Id then_label = ctx.OpLabel();
        const Id merge = ctx.OpLabel();
        ctx.OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
        ctx.OpBranchConditional(condition, then_label, merge);
        Begin(then_label);
        then();
        ctx.OpBranch(merge);
        Begin(merge);
    }

    /// if (condition) { then(); } else { otherwise(); }
    template <typename Then, typename Otherwise>
    void Either(Id condition, Then&& then, Otherwise&& otherwise) {
        const Id then_label = ctx.OpLabel();
        const Id else_label = ctx.OpLabel();
        const Id merge = ctx.OpLabel();
        ctx.OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
        ctx.OpBranchConditional(condition, then_label, else_label);
        Begin(then_label);
        then();
        ctx.OpBranch(merge);
        Begin(else_label);
        otherwise();
        ctx.OpBranch(merge);
        Begin(merge);
    }

    /// condition ? then() : otherwise, with then()'s code run only when the condition holds.
    /// `otherwise` is a value from before the branch.
    template <typename Then>
    Id Choose(Id type, Id condition, Id otherwise, Then&& then) {
        const Id before = block;
        const Id then_label = ctx.OpLabel();
        const Id merge = ctx.OpLabel();
        ctx.OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
        ctx.OpBranchConditional(condition, then_label, merge);
        Begin(then_label);
        const Id value = then();
        const Id last = block;
        ctx.OpBranch(merge);
        Begin(merge);
        return ctx.OpPhi(type, value, last, otherwise, before);
    }

    // ---- Small helpers.

    Id X(Id vector, u32 component) {
        return ctx.OpCompositeExtract(f32_type, vector, component);
    }
    Id Word(Id vector, u32 component) {
        return ctx.OpCompositeExtract(u32_type, vector, component);
    }
    Id Rgb(Id vector) {
        return ctx.OpVectorShuffle(vec3_type, vector, vector, 0u, 1u, 2u);
    }
    Id Vec3(Id x, Id y, Id z) {
        return ctx.OpCompositeConstruct(vec3_type, x, y, z);
    }
    /// 1 where the condition holds, else 0.
    Id Share(Id condition) {
        return ctx.OpSelect(f32_type, condition, one, zero);
    }
    /// a + (b - a) * share.
    Id Mix(Id a, Id b, Id share) {
        return ctx.OpFAdd(vec3_type, a,
                          ctx.OpVectorTimesScalar(vec3_type, ctx.OpFSub(vec3_type, b, a), share));
    }
    Id And(Id a, Id b) {
        return ctx.OpLogicalAnd(bool_type, a, b);
    }
    /// Whether the draw's mode has the bit.
    Id Has(u32 mode_bit) {
        return ctx.OpINotEqual(bool_type, ctx.OpBitwiseAnd(u32_type, mode, ctx.ConstU32(mode_bit)),
                               ctx.u32_zero_value);
    }
    /// base + index * stride, as a 64-bit address.
    Id Offset(Id base, Id index, u32 stride) {
        return ctx.OpIAdd(ctx.U64, base,
                          ctx.OpIMul(ctx.U64, ctx.OpUConvert(ctx.U64, index),
                                     ctx.Constant(ctx.U64, u64(stride))));
    }
    /// A 64-bit address from its two halves.
    Id Address(Id low, Id high) {
        return ctx.OpBitwiseOr(ctx.U64, ctx.OpUConvert(ctx.U64, low),
                               ctx.OpShiftLeftLogical(ctx.U64, ctx.OpUConvert(ctx.U64, high),
                                                      ctx.Constant(ctx.U64, u64(32))));
    }
    Id LoadVec4(Id address) {
        return ctx.OpLoad(vec4_type, ctx.OpConvertUToPtr(f32x4_ptr, address),
                          spv::MemoryAccessMask::Aligned, 16u);
    }
    /// A float row of the header.
    Id Row(u32 offset) {
        return LoadVec4(ctx.Constant(ctx.U64, ParticleLight::address + offset));
    }
    /// A u32 row of the header.
    Id Words(u32 offset) {
        return ctx.OpLoad(
            ctx.U32[4],
            ctx.OpConvertUToPtr(u32x4_ptr, ctx.Constant(ctx.U64, ParticleLight::address + offset)),
            spv::MemoryAccessMask::Aligned, 16u);
    }
    /// The value of the draw's first colour output; none when it is not a float colour with
    /// alpha.
    Id FirstColour() {
        const auto& output = ctx.frag_outputs[0];
        if (!Sirit::ValidId(output.id) || output.is_integer || output.num_components != 4 ||
            output.component_type.value != f32_type.value) {
            return Id{};
        }
        return ctx.OpLoad(vec4_type, output.id);
    }
    /// A cell's index in the volume's buffers from its three wrapped coordinates (VolumeIndex
    /// in rt_bounce.comp).
    Id CellIndex(const std::array<Id, 3>& wrapped) {
        return ctx.OpConvertFToU(
            u32_type,
            ctx.OpFAdd(f32_type,
                       ctx.OpFMul(f32_type,
                                  ctx.OpFAdd(f32_type, ctx.OpFMul(f32_type, wrapped[2], cells[1]),
                                             wrapped[1]),
                                  cells[0]),
                       wrapped[0]));
    }
    /// Maps a window cell coordinate (clamped into the window) to its place in the buffers.
    /// The volume scrolls with the camera, so a world cell keeps its slot (positive modulo).
    Id Wrapped(Id local, u32 axis) {
        const Id last = ctx.OpFSub(f32_type, cells[axis], one);
        const Id world =
            ctx.OpFAdd(f32_type, ctx.OpFClamp(f32_type, local, zero, last), X(window, axis));
        return ctx.OpFMod(f32_type, world, cells[axis]);
    }
    /// Whether the window cell coordinate lies inside the window.
    Id InWindow(Id local, u32 axis) {
        return And(
            ctx.OpFOrdGreaterThanEqual(bool_type, local, zero),
            ctx.OpFOrdLessThanEqual(bool_type, local, ctx.OpFSub(f32_type, cells[axis], one)));
    }

    // ---- The stages.

    /// Finds the fragment's view position from its depth (as ViewFromDepth in rt_bounce.comp),
    /// its place in the light volume's window, and the cell it lies in.
    void Locate() {
        const Id dims = Words(ParticleLight::DimsOffset);
        window = Row(ParticleLight::WindowOffset);
        const std::array<Id, 3> inv_view{Row(ParticleLight::InvViewOffset),
                                         Row(ParticleLight::InvViewOffset + 16),
                                         Row(ParticleLight::InvViewOffset + 32)};
        proj = Row(ParticleLight::ProjOffset);
        screen = Row(ParticleLight::ScreenOffset);
        coord = ctx.OpLoad(vec4_type, ctx.frag_coord);
        for (u32 i = 0; i < 2; ++i) {
            pixel[i] = ctx.OpConvertFToU(u32_type, X(coord, i));
        }
        for (u32 i = 0; i < 3; ++i) {
            cells[i] = ctx.OpConvertUToF(f32_type, Word(dims, i));
        }
        cell_count =
            ctx.OpIMul(u32_type, ctx.OpIMul(u32_type, Word(dims, 0), Word(dims, 1)), Word(dims, 2));
        light_half = Word(dims, 3);

        const auto uv = [&](u32 i) {
            return ctx.OpFDiv(f32_type, ctx.OpFSub(f32_type, X(coord, i), X(screen, 2 + i)),
                              X(screen, i));
        };
        const Id ndc_x = ctx.OpFSub(f32_type, ctx.OpFMul(f32_type, uv(0), two), one);
        const Id ndc_y = ctx.OpFSub(f32_type, one, ctx.OpFMul(f32_type, uv(1), two));
        view_z = ctx.OpFDiv(f32_type, X(proj, 3),
                            ctx.OpFMin(f32_type, ctx.OpFSub(f32_type, X(coord, 2), X(proj, 2)),
                                       ctx.Constant(f32_type, -1e-8f)));
        const Id view = ctx.OpCompositeConstruct(
            vec4_type, ctx.OpFDiv(f32_type, ctx.OpFMul(f32_type, ndc_x, view_z), X(proj, 0)),
            ctx.OpFDiv(f32_type, ctx.OpFMul(f32_type, ndc_y, view_z), X(proj, 1)), view_z, one);

        // Window-relative cell coordinates, with cell centres at whole numbers. For the nearest
        // cell: whether it is inside the window, and how far the fragment lies inside the
        // window's nearest face.
        std::array<Id, 3> nearest_wrapped;
        inside_window = ctx.ConstantTrue(bool_type);
        for (u32 i = 0; i < 3; ++i) {
            const Id at =
                ctx.OpFSub(f32_type,
                           ctx.OpFSub(f32_type,
                                      ctx.OpFDiv(f32_type, ctx.OpDot(f32_type, inv_view[i], view),
                                                 X(window, 3)),
                                      X(window, i)),
                           half);
            cell_low[i] = ctx.OpFloor(f32_type, at);
            cell_share[i] = ctx.OpFSub(f32_type, at, cell_low[i]);
            const Id nearest =
                ctx.OpFAdd(f32_type, cell_low[i],
                           ctx.OpFloor(f32_type, ctx.OpFAdd(f32_type, cell_share[i], half)));
            inside_window = And(inside_window, InWindow(nearest, i));
            nearest_wrapped[i] = Wrapped(nearest, i);
            const Id face = ctx.OpFMin(f32_type, at, ctx.OpFSub(f32_type, cells[i], at));
            window_depth = i == 0 ? face : ctx.OpFMin(f32_type, window_depth, face);
        }
        cell_index = CellIndex(nearest_wrapped);
    }

    /// Whether the fragment is at the smoke probe's pixel. `probe` is the header's ProbeOffset
    /// row.
    Id AtProbe(Id probe) {
        return And(ctx.OpIEqual(bool_type, pixel[0], Word(probe, 0)),
                   ctx.OpIEqual(bool_type, pixel[1], Word(probe, 1)));
    }
    /// A pointer to word `index` of the stats buffer whose address the probe's row holds.
    Id StatsWord(Id probe, Id index) {
        return ctx.OpConvertUToPtr(u32_ptr,
                                   Offset(Address(Word(probe, 2), Word(probe, 3)), index, 4));
    }

    /// The smoke probe. The fragment at the probed pixel writes its colour, the draw's mode
    /// and slot, and whether it lies in the window to the stats buffer (RtBounce logs them as
    /// `RT smoke probe:`). It also sets its texture slot's bit in the probe's slot set, so the
    /// menu can list every texture drawn at that pixel, not only the front one.
    void Probe(Id param, Id colour) {
        const Id probe = Words(ParticleLight::ProbeOffset);
        When(AtProbe(probe), [&] {
            const auto word = [&](Id index) { return StatsWord(probe, index); };
            const auto store = [&](u32 index, Id value) {
                ctx.OpStore(word(ctx.ConstU32(index)), value, spv::MemoryAccessMask::Aligned, 4u);
            };
            ctx.OpAtomicIAdd(u32_type, word(ctx.ConstU32(ParticleLight::ProbeCountWord)),
                             device_scope, ctx.u32_zero_value, ctx.ConstU32(1u));
            for (u32 i = 0; i < 4; ++i) {
                store(ParticleLight::ProbeColourWord + i, ctx.OpBitcast(u32_type, X(colour, i)));
            }
            store(ParticleLight::ProbeParamWord, param);
            store(ParticleLight::ProbeInsideWord,
                  ctx.OpSelect(u32_type, inside_window, ctx.ConstU32(1u), ctx.u32_zero_value));
            NoteProbeSlot(probe);
        });
    }

    void NoteProbeSlot(Id probe) {
        const Id set_word =
            ctx.OpIAdd(u32_type, ctx.ConstU32(ParticleLight::ProbeSlotsWord),
                       ctx.OpShiftRightLogical(u32_type, slot, ctx.ConstU32(5u)));
        const Id slot_bit = ctx.OpShiftLeftLogical(
            u32_type, ctx.ConstU32(1u), ctx.OpBitwiseAnd(u32_type, slot, ctx.ConstU32(31u)));
        ctx.OpAtomicOr(u32_type, StatsWord(probe, set_word), device_scope, ctx.u32_zero_value,
                       slot_bit);
    }

    /// The smoke probe's second part: a relit fragment at the probed pixel records what lit
    /// it (ParticleLight::ProbeLightWord). `fog` is FogLight's result, `volume_light` the
    /// light volume's light and `sure` that light's confidence.
    void ProbeLight(Id fog, Id volume_light, Id sure) {
        const Id probe = Words(ParticleLight::ProbeOffset);
        When(AtProbe(probe), [&] {
            const std::array<Id, ParticleLight::ProbeLightWords> values{
                X(fog, 0),          X(fog, 1),          X(fog, 2),
                X(fog, 3),          X(volume_light, 0), X(volume_light, 1),
                X(volume_light, 2), sure,               ctx.OpFAbs(f32_type, view_z)};
            for (u32 i = 0; i < values.size(); ++i) {
                ctx.OpStore(StatsWord(probe, ctx.ConstU32(ParticleLight::ProbeLightWord + i)),
                            ctx.OpBitcast(u32_type, values[i]), spv::MemoryAccessMask::Aligned, 4u);
            }
        });
    }

    /// The fog amount of the draw's mist mark: the header's table at the draw's slot.
    Id MistAmount() {
        const Id index = ctx.OpUMin(u32_type, slot, ctx.ConstU32(ParticleLight::MistSlots - 1));
        const Id row = LoadVec4(
            Offset(ctx.Constant(ctx.U64, ParticleLight::address + ParticleLight::MistAmountsOffset),
                   ctx.OpShiftRightLogical(u32_type, index, ctx.ConstU32(2u)), 16));
        return ctx.OpVectorExtractDynamic(f32_type, row,
                                          ctx.OpBitwiseAnd(u32_type, index, ctx.ConstU32(3u)));
    }

    /// Interleaved gradient noise per pixel (0-1), for unbiased rounding of a fixed-point sum.
    Id Dither() {
        const Id sum = ctx.OpFAdd(
            f32_type, ctx.OpFMul(f32_type, X(coord, 0), ctx.Constant(f32_type, 0.06711056f)),
            ctx.OpFMul(f32_type, X(coord, 1), ctx.Constant(f32_type, 0.00583715f)));
        return ctx.OpFract(f32_type, ctx.OpFMul(f32_type, ctx.Constant(f32_type, 52.9829189f),
                                                ctx.OpFract(f32_type, sum)));
    }

    /// The splat (ParticleLight::ModeSplat): one fragment in 16 (a 4 x 4 stipple) inside the
    /// window feeds the cell it lies in (a uvec4 per cell, after the three light regions).
    /// Marked mist adds its alpha times its mark's amount, either as a sum in x and a count in
    /// y (the presence PARTICLE_VOLUME reads in rt_bounce.comp) or, in the sprites' shape, as
    /// an opacity per metre in z (FOG_SHAPE). Relit smoke always adds its opacity per metre in
    /// w, a channel of its own.
    void Splat(Id alpha) {
        const Id relit = Has(ParticleLight::ModeRelit);
        const Id shaped = ctx.OpFOrdGreaterThan(
            bool_type, X(Row(ParticleLight::FogFeedOffset), 0), half);
        // When the opacity per metre is measured, every fragment with any alpha counts: the
        // faint ones add up to the sprites' outline.
        const Id measured = ctx.OpLogicalOr(bool_type, relit, shaped);
        const Id on_stipple = ctx.OpIEqual(
            bool_type,
            ctx.OpBitwiseAnd(u32_type, ctx.OpBitwiseOr(u32_type, pixel[0], pixel[1]),
                             ctx.ConstU32(3u)),
            ctx.u32_zero_value);
        const Id visible = ctx.OpFOrdGreaterThan(
            bool_type, alpha,
            ctx.OpSelect(f32_type, measured, ctx.Constant(f32_type, 0.001f),
                         ctx.Constant(f32_type, 0.02f)));
        const Id splats =
            And(And(Has(ParticleLight::ModeSplat), on_stipple), And(visible, inside_window));
        When(splats, [&] {
            const Id amount =
                ctx.OpFMul(f32_type, alpha, ctx.OpSelect(f32_type, relit, one, MistAmount()));
            const Id samples = Offset(
                ctx.Constant(ctx.U64, ParticleLight::address + ParticleLight::HeaderBytes),
                cell_count, 48);
            const Id cell = Offset(samples, cell_index, 16);
            const auto add = [&](Id offset, Id value) {
                ctx.OpAtomicIAdd(u32_type,
                                 ctx.OpConvertUToPtr(u32_ptr, ctx.OpIAdd(ctx.U64, cell, offset)),
                                 device_scope, ctx.u32_zero_value, value);
            };
            const auto word = [&](u32 index) { return ctx.Constant(ctx.U64, u64(index) * 4); };
            Either(
                measured,
                [&] {
                    // The sprites' opacity per metre in the cell, as if the camera saw all of
                    // it: the alpha times the area of this fragment's 4 x 4 block at its
                    // depth, over the cell's volume. A pixel spans 2 z / (projection scale *
                    // screen size) on each axis. Fixed point scaled by 2^20 (ShapeScale in
                    // rt_bounce.comp), dithered so faint fragments still add up correctly.
                    const Id cell_size = X(window, 3);
                    const Id across = ctx.OpFMul(
                        f32_type,
                        ctx.OpFAbs(f32_type, ctx.OpFMul(f32_type, X(proj, 0), X(proj, 1))),
                        ctx.OpFMul(f32_type, X(screen, 0), X(screen, 1)));
                    const Id volume = ctx.OpFMul(f32_type, cell_size,
                                                 ctx.OpFMul(f32_type, cell_size, cell_size));
                    const Id area = ctx.OpFDiv(
                        f32_type,
                        ctx.OpFMul(f32_type, ctx.Constant(f32_type, 64.0f),
                                   ctx.OpFMul(f32_type, view_z, view_z)),
                        ctx.OpFMax(f32_type, ctx.OpFMul(f32_type, across, volume),
                                   ctx.Constant(f32_type, 1e-12f)));
                    const Id opacity =
                        ctx.OpFMin(f32_type, ctx.OpFMul(f32_type, amount, area), one);
                    add(ctx.OpSelect(ctx.U64, relit, word(3), word(2)),
                        ctx.OpConvertFToU(
                            u32_type,
                            ctx.OpFAdd(f32_type,
                                       ctx.OpFMul(f32_type, opacity,
                                                  ctx.Constant(f32_type, 1048576.0f)),
                                       Dither())));
                },
                [&] {
                    // The alpha sum scaled by 256, and the count.
                    add(word(0),
                        ctx.OpConvertFToU(u32_type, ctx.OpFMul(f32_type, amount,
                                                               ctx.Constant(f32_type, 256.0f))));
                    add(word(1), ctx.ConstU32(1u));
                });
        });
    }

    /// The light volume's light at the fragment: trilinear over the eight cells around it,
    /// weighted by each cell's confidence. Returns the weighted sum in rgb and the sum of the
    /// weights in w.
    Id VolumeLight() {
        // The light half written this frame. The halves follow the header, 16 bytes per cell.
        const Id light_base =
            Offset(ctx.Constant(ctx.U64, ParticleLight::address + ParticleLight::HeaderBytes),
                   ctx.OpIMul(u32_type, light_half, cell_count), 16);
        Id sum{}, weights{};
        for (u32 corner = 0; corner < 8; ++corner) {
            Id inside{}, trilinear{};
            std::array<Id, 3> wrapped;
            for (u32 i = 0; i < 3; ++i) {
                const bool high = ((corner >> i) & 1u) != 0;
                const Id local = high ? ctx.OpFAdd(f32_type, cell_low[i], one) : cell_low[i];
                const Id in = InWindow(local, i);
                inside = Sirit::ValidId(inside) ? And(inside, in) : in;
                wrapped[i] = Wrapped(local, i);
                const Id t = high ? cell_share[i] : ctx.OpFSub(f32_type, one, cell_share[i]);
                trilinear = Sirit::ValidId(trilinear) ? ctx.OpFMul(f32_type, trilinear, t) : t;
            }
            const Id cell = LoadVec4(Offset(light_base, CellIndex(wrapped), 16));
            const Id weight =
                ctx.OpFMul(f32_type, ctx.OpFMul(f32_type, trilinear, X(cell, 3)), Share(inside));
            const Id rgb = ctx.OpVectorTimesScalar(vec3_type, Rgb(cell), weight);
            sum = Sirit::ValidId(sum) ? ctx.OpFAdd(vec3_type, sum, rgb) : rgb;
            weights = Sirit::ValidId(weights) ? ctx.OpFAdd(f32_type, weights, weight) : weight;
        }
        return ctx.OpCompositeConstruct(vec4_type, X(sum, 0), X(sum, 1), X(sum, 2), weights);
    }

    /// The volumetric fog's light at the fragment (header, ParticleLight::FroxelLightOffset),
    /// from last frame's froxels around its pixel and depth, trilinear over those that hold
    /// fog. A froxel's scattered light divided by its density and the fog's colour is the
    /// light of the sun and the lamps with their shadows. Returns the light in rgb and the
    /// share the froxels supplied in w (0-1; 0 when no fog ran). One fragment in 16 marks its
    /// froxel, so the fog lights that froxel next frame even where it holds no fog itself.
    Id FogLight() {
        const Id source = Words(ParticleLight::FroxelLightOffset);
        const Id froxel_count = Word(source, 2);
        const Id none = ctx.ConstantNull(vec4_type);
        const Id fog_ran = ctx.OpINotEqual(bool_type, froxel_count, ctx.u32_zero_value);
        return Choose(vec4_type, fog_ran, none, [&] {
            const Id grid = Row(ParticleLight::FroxelGridOffset); // tile, slices, near, far
            const Id tile = ctx.OpFMax(f32_type, X(grid, 0), one);
            const Id slices = ctx.OpFMax(f32_type, X(grid, 1), one);
            const Id grid_near = ctx.OpFMax(f32_type, X(grid, 2), ctx.Constant(f32_type, 1e-3f));
            const Id grid_far =
                ctx.OpFMax(f32_type, X(grid, 3), ctx.OpFMul(f32_type, grid_near, two));
            const Id depth = ctx.OpFAbs(f32_type, view_z);
            const Id in_reach = ctx.OpFOrdLessThan(bool_type, depth, grid_far);
            // The slices are exponential between the near and the far depth.
            const Id slice = ctx.OpFMul(
                f32_type,
                ctx.OpFDiv(
                    f32_type,
                    ctx.OpLog(f32_type, ctx.OpFDiv(f32_type, ctx.OpFMax(f32_type, depth, grid_near),
                                                   grid_near)),
                    ctx.OpLog(f32_type, ctx.OpFDiv(f32_type, grid_far, grid_near))),
                slices);
            const std::array<Id, 3> counts{
                ctx.OpCeil(f32_type, ctx.OpFDiv(f32_type, X(screen, 0), tile)),
                ctx.OpCeil(f32_type, ctx.OpFDiv(f32_type, X(screen, 1), tile)), slices};
            const std::array<Id, 3> froxel{ctx.OpFDiv(f32_type, X(coord, 0), tile),
                                           ctx.OpFDiv(f32_type, X(coord, 1), tile), slice};
            const Id froxels = Address(Word(source, 0), Word(source, 1));
            const Id last_froxel = ctx.OpISub(u32_type, froxel_count, ctx.ConstU32(1u));
            // A froxel's index from its three coordinates (FroxelIndex in rt_bounce.comp), each
            // clamped into the grid.
            const auto froxel_index = [&](const std::array<Id, 3>& at) {
                std::array<Id, 3> c;
                for (u32 i = 0; i < 3; ++i) {
                    c[i] =
                        ctx.OpFClamp(f32_type, at[i], zero, ctx.OpFSub(f32_type, counts[i], one));
                }
                const Id index = ctx.OpConvertFToU(
                    u32_type,
                    ctx.OpFAdd(f32_type,
                               ctx.OpFMul(f32_type,
                                          ctx.OpFAdd(f32_type,
                                                     ctx.OpFMul(f32_type, c[2], counts[1]), c[1]),
                                          counts[0]),
                               c[0]));
                return ctx.OpUMin(u32_type, index, last_froxel);
            };
            // The eight froxels around the fragment (their centres at whole numbers + 0.5).
            std::array<Id, 3> first, share;
            for (u32 i = 0; i < 3; ++i) {
                const Id at = ctx.OpFSub(f32_type, froxel[i], half);
                first[i] = ctx.OpFloor(f32_type, at);
                share[i] = ctx.OpFSub(f32_type, at, first[i]);
            }
            Id sum{}, weights{};
            for (u32 corner = 0; corner < 8; ++corner) {
                std::array<Id, 3> at;
                Id trilinear{};
                for (u32 i = 0; i < 3; ++i) {
                    const bool high = ((corner >> i) & 1u) != 0;
                    at[i] = high ? ctx.OpFAdd(f32_type, first[i], one) : first[i];
                    const Id t = high ? share[i] : ctx.OpFSub(f32_type, one, share[i]);
                    trilinear = Sirit::ValidId(trilinear) ? ctx.OpFMul(f32_type, trilinear, t) : t;
                }
                const Id value = LoadVec4(Offset(froxels, froxel_index(at), 16));
                const Id density = X(value, 3);
                const Id weight = ctx.OpSelect(
                    f32_type, ctx.OpFOrdGreaterThan(bool_type, density, zero), trilinear, zero);
                const Id rgb = ctx.OpVectorTimesScalar(
                    vec3_type, Rgb(value),
                    ctx.OpFDiv(f32_type, weight,
                               ctx.OpFMax(f32_type, density, ctx.Constant(f32_type, 1e-20f))));
                sum = Sirit::ValidId(sum) ? ctx.OpFAdd(vec3_type, sum, rgb) : rgb;
                weights = Sirit::ValidId(weights) ? ctx.OpFAdd(f32_type, weights, weight) : weight;
            }
            const Id light = ctx.OpFMul(
                vec3_type,
                ctx.OpVectorTimesScalar(
                    vec3_type, sum,
                    ctx.OpFDiv(f32_type, one,
                               ctx.OpFMax(f32_type, weights, ctx.Constant(f32_type, 1e-4f)))),
                Rgb(Row(ParticleLight::FogColourOffset)));
            // Nothing from beyond the grid's far depth.
            const Id given =
                ctx.OpSelect(f32_type, in_reach, ctx.OpFClamp(f32_type, weights, zero, one), zero);
            const Id result =
                ctx.OpCompositeConstruct(vec4_type, X(light, 0), X(light, 1), X(light, 2), given);
            // Mark this fragment's own froxel, on a 4 x 4 stipple of the pixels.
            const Id on_stipple = ctx.OpIEqual(
                bool_type,
                ctx.OpBitwiseAnd(u32_type, ctx.OpBitwiseOr(u32_type, pixel[0], pixel[1]),
                                 ctx.ConstU32(3u)),
                ctx.u32_zero_value);
            When(And(on_stipple, in_reach), [&] {
                const std::array<Id, 3> own{ctx.OpFloor(f32_type, froxel[0]),
                                            ctx.OpFloor(f32_type, froxel[1]),
                                            ctx.OpFloor(f32_type, froxel[2])};
                const Id index = ctx.OpUMin(u32_type, froxel_index(own),
                                            ctx.ConstU32(ParticleLight::FroxelCapacity - 1));
                const Id address =
                    Offset(ctx.Constant(ctx.U64, ParticleLight::froxel_marks_address), index, 4);
                ctx.OpStore(ctx.OpConvertUToPtr(u32_ptr, address), ctx.ConstU32(1u),
                            spv::MemoryAccessMask::Aligned, 4u);
            });
            return result;
        });
    }

    /// The factor a relit fragment's colour is multiplied by (ParticleLight::ModeRelit; 1 for
    /// any other draw): the light around it divided by the reference, its brightest channel
    /// limited to the largest factor. The header's light colour says how much of the light's own
    /// colour the sprite takes (0: its brightness only). The fog's light counts by the share the froxels
    /// supplied, the light volume's for the rest. Where neither has data (the volume's edge,
    /// the far sky) the game's own colour stays.
    Id RelitFactor() {
        const Id ones = Vec3(one, one, one);
        return Choose(vec3_type, Has(ParticleLight::ModeRelit), ones, [&] {
            // 1 / reference, largest, light colour
            const Id scales = Row(ParticleLight::ScalesOffset);
            const Id volume = VolumeLight();
            const Id fog = FogLight();
            const Id sure = X(volume, 3);
            const Id fog_share = X(fog, 3);
            const Id volume_light = ctx.OpVectorTimesScalar(
                vec3_type, Rgb(volume),
                ctx.OpFDiv(f32_type, one,
                           ctx.OpFMax(f32_type, sure, ctx.Constant(f32_type, 1e-4f))));
            const Id full_light = Mix(volume_light, Rgb(fog), fog_share);
            const Id luminance = ctx.OpDot(
                f32_type, full_light,
                Vec3(ctx.Constant(f32_type, 0.2126f), ctx.Constant(f32_type, 0.7152f),
                     ctx.Constant(f32_type, 0.0722f)));
            const Id light =
                Mix(Vec3(luminance, luminance, luminance), full_light, X(scales, 2));
            ProbeLight(fog, volume_light, sure);
            // Limited by the brightest channel so the light keeps its colour. Clamping each
            // channel separately shifts the hue of bright coloured light such as a fire's.
            const Id largest = X(scales, 1);
            const Id scaled = ctx.OpVectorTimesScalar(vec3_type, light, X(scales, 0));
            const Id peak = ctx.OpFMax(f32_type, X(scaled, 0),
                                       ctx.OpFMax(f32_type, X(scaled, 1), X(scaled, 2)));
            const Id lit = ctx.OpVectorTimesScalar(
                vec3_type, scaled,
                ctx.OpFMin(f32_type, one,
                           ctx.OpFDiv(f32_type, largest,
                                      ctx.OpFMax(f32_type, peak, ctx.Constant(f32_type, 1e-6f)))));
            const Id known = ctx.OpFMax(
                f32_type, fog_share,
                ctx.OpFClamp(f32_type, ctx.OpFMul(f32_type, sure, ctx.Constant(f32_type, 4.0f)),
                             zero, one));
            return Mix(ones, lit, known);
        });
    }

    /// How much of the fragment is left out of the picture (ParticleLight::ModeInvisible): 1
    /// inside the volume's window, where the fog replaces the mist, fading back to fully drawn
    /// over HideFade cells beyond its faces. Without the fade, a mist bank spanning the
    /// window's edge is cut flat.
    Id HiddenShare() {
        constexpr float HideFade = 8.0f;
        const Id share = ctx.OpFClamp(
            f32_type,
            ctx.OpFAdd(f32_type, one,
                       ctx.OpFDiv(f32_type, window_depth, ctx.Constant(f32_type, HideFade))),
            zero, one);
        return ctx.OpSelect(f32_type, Has(ParticleLight::ModeInvisible), share, zero);
    }

    /// The debug view's colour (ParticleLight::ModeDebug): white for mist the fog replaces
    /// (inside the window), pink for a lit sprite, and for any other sprite a hue per texture
    /// slot, stepped by the golden ratio, at half brightness.
    Id DebugColour() {
        const Id turns = ctx.OpFMul(f32_type, ctx.OpConvertUToF(f32_type, slot),
                                    ctx.Constant(f32_type, 0.6180339f));
        const Id hue6 =
            ctx.OpFMul(f32_type, ctx.OpFract(f32_type, turns), ctx.Constant(f32_type, 6.0f));
        const auto channel = [&](float centre, bool red) {
            const Id away =
                ctx.OpFAbs(f32_type, ctx.OpFSub(f32_type, hue6, ctx.Constant(f32_type, centre)));
            const Id raw = red ? ctx.OpFSub(f32_type, away, one) : ctx.OpFSub(f32_type, two, away);
            return ctx.OpFMul(f32_type, ctx.OpFClamp(f32_type, raw, zero, one), half);
        };
        const Id texture = Vec3(channel(3.0f, true), channel(2.0f, false), channel(4.0f, false));
        const Id white = Vec3(one, one, one);
        const Id pink = Vec3(one, half, ctx.Constant(f32_type, 0.75f));
        const Id taken = And(Has(ParticleLight::ModeMist), inside_window);
        return Mix(Mix(texture, white, Share(taken)), pink, Share(Has(ParticleLight::ModeRelit)));
    }

    /// Writes every float colour output: its rgb times the factor (or the debug colour), then
    /// colour and alpha times the share that is not hidden.
    void Write(Id factor, Id hidden, Id debug_colour) {
        const Id debug = Share(Has(ParticleLight::ModeDebug));
        const Id shown = ctx.OpFSub(f32_type, one, hidden);
        for (u32 i = 0; i < IR::NumRenderTargets; ++i) {
            const auto& output = ctx.frag_outputs[i];
            if (!Sirit::ValidId(output.id) || output.is_integer || output.num_components < 3 ||
                output.component_type.value != f32_type.value ||
                ctx.runtime_info.hw.fs.dual_source_blending) {
                continue;
            }
            const Id type = ctx.F32[output.num_components];
            const Id value = ctx.OpLoad(type, output.id);
            const Id lit = ctx.OpFMul(
                vec3_type, ctx.OpVectorShuffle(vec3_type, value, value, 0u, 1u, 2u), factor);
            const Id rgb = ctx.OpVectorTimesScalar(vec3_type, Mix(lit, debug_colour, debug), shown);
            if (output.num_components == 3) {
                ctx.OpStore(output.id, rgb);
                continue;
            }
            const Id alpha = ctx.OpFMul(f32_type, X(value, 3), shown);
            ctx.OpStore(output.id, ctx.OpCompositeInsert(
                                       type, alpha,
                                       ctx.OpVectorShuffle(type, rgb, value, 0u, 1u, 2u, 6u), 3u));
        }
    }

    EmitContext& ctx;
    Id u32_type, f32_type, vec3_type, vec4_type, bool_type;
    Id u32_ptr, u32x4_ptr, f32x4_ptr;
    Id zero, half, one, two, device_scope;
    Id block; ///< the block being emitted into (Begin)
    // The draw.
    Id mode, slot;
    // The fragment (Locate).
    Id window, proj, screen;      ///< the header's rows
    Id coord;                     ///< gl_FragCoord
    std::array<Id, 2> pixel;      ///< its pixel, u32
    Id view_z;                    ///< its view depth (negative)
    std::array<Id, 3> cells;      ///< the volume's size (cells, float)
    Id cell_count, light_half;    ///< u32: cells in the volume, the light half to read
    std::array<Id, 3> cell_low;   ///< the window cell below the fragment
    std::array<Id, 3> cell_share; ///< how far (0-1) toward the next cell
    Id cell_index;                ///< the nearest cell's index in the volume's buffers
    Id inside_window;             ///< the nearest cell lies inside the window
    Id window_depth;              ///< cells inside the window's nearest face (< 0: outside)
};

} // namespace

// Apply projection jitter after recording unjittered positions for object motion.
// The viewport remains fixed, so its clipping bounds cannot expose an edge row.
static void EmitProjectionJitter(EmitContext& ctx) {
    const Id type = ctx.F32[1];
    const Id position = ctx.OpLoad(ctx.F32[4], ctx.output_position);
    const Id w = ctx.OpCompositeExtract(type, position, 3u);
    Id result = position;
    for (u32 axis = 0; axis < 2; ++axis) {
        const Id pointer = ctx.OpAccessChain(
            ctx.TypePointer(spv::StorageClass::PushConstant, type),
            ctx.push_data_block, ctx.ConstU32(axis == 0 ? PushData::XOffsetIndex
                                                      : PushData::YOffsetIndex));
        const Id jitter = ctx.OpLoad(type, pointer);
        const Id coordinate = ctx.OpCompositeExtract(type, position, axis);
        const Id shifted = ctx.OpFAdd(type, coordinate, ctx.OpFMul(type, jitter, w));
        result = ctx.OpCompositeInsert(ctx.F32[4], shifted, result, axis);
    }
    ctx.OpStore(ctx.output_position, result);
}

void EmitEpilogue(EmitContext& ctx) {
    if (ctx.FragmentParticleLight()) {
        ParticleEpilogue{ctx}.Emit();
    }
    if (ctx.VertexRtCapture()) {
        EmitVertexRtCapture(ctx);
    }
    if (Sirit::ValidId(ctx.motion_out_cur)) {
        EmitVertexMotion(ctx);
    }
    if (Sirit::ValidId(ctx.motion_frag_out)) {
        EmitFragmentMotion(ctx);
    }
    if (ctx.hw_stage == HwStage::Vertex &&
        ctx.runtime_info.hw.vs.emulate_depth_negative_one_to_one) {
        ConvertDepthMode(ctx);
    }
    if (ctx.hw_stage == HwStage::Vertex && ctx.runtime_info.hw.vs.clip_disable) {
        ConvertPositionToClipSpace(ctx);
    } else if (ctx.hw_stage == HwStage::Vertex && Sirit::ValidId(ctx.output_position)) {
        EmitProjectionJitter(ctx);
    }
}

void EmitDiscard(EmitContext& ctx) {
    ctx.OpDemoteToHelperInvocationEXT();
}

void EmitDiscardCond(EmitContext& ctx, Id condition) {
    const Id kill_label{ctx.OpLabel()};
    const Id merge_label{ctx.OpLabel()};
    ctx.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(condition, kill_label, merge_label);
    ctx.AddLabel(kill_label);
    ctx.OpDemoteToHelperInvocationEXT();
    ctx.OpBranch(merge_label);
    ctx.AddLabel(merge_label);
}

void EmitEmitVertex(EmitContext& ctx) {
    ctx.OpEmitVertex();
}

void EmitEmitPrimitive(EmitContext& ctx) {
    ctx.OpEndPrimitive();
}

void EmitEmitVertex(EmitContext& ctx, const IR::Value& stream) {
    UNREACHABLE_MSG("Geometry streams");
}

void EmitEndPrimitive(EmitContext& ctx, const IR::Value& stream) {
    UNREACHABLE_MSG("Geometry streams");
}

void EmitDebugPrint(EmitContext& ctx, IR::Inst* inst, Id fmt, Id arg0, Id arg1, Id arg2, Id arg3) {
    IR::DebugPrintFlags flags = inst->Flags<IR::DebugPrintFlags>();
    std::array<Id, IR::DEBUGPRINT_NUM_FORMAT_ARGS> fmt_args = {arg0, arg1, arg2, arg3};
    auto fmt_args_span = std::span<Id>(fmt_args.begin(), fmt_args.begin() + flags.num_args);
    ctx.OpDebugPrintf(fmt, fmt_args_span);
}

Id EmitMemtime(EmitContext& ctx) {
    if (ctx.profile.supports_shader_subgroup_clock) {
        return ctx.OpReadClockKHR(ctx.U64, ctx.ConstU32(std::to_underlying(spv::Scope::Subgroup)));
    } else {
        return ctx.Constant(ctx.U64, 1U);
    }
}

} // namespace Shader::Backend::SPIRV
