// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/passes/resource_pass.h"
#include "shader_recompiler/ir/program.h"

namespace Shader {
struct Profile;
void InjectClipDistanceAttributes(IR::Program& program, RuntimeInfo& runtime_info);
} // namespace Shader

namespace Shader::Optimization {

void SsaRewritePass(IR::Program& program);
void SsaRepairPass(IR::Program& program);
void PhiSimplificationPass(IR::Program& program);
void InverseBallotEliminationPass(IR::Program& program);
void LowerWave64BallotPass(IR::Program& program, const RuntimeInfo& runtime_info,
                           const Profile& profile);
void LowerHardwareIntrinsics(IR::Program& program);
void LowerPhisToRegsPass(IR::Program& program);
void DeadCodeEliminationPass(IR::Program& program);
/// bbport: exact integers from interpolated float varyings on GPUs without manual interpolation.
void InterpolatedIntegerPass(IR::Program& program);
void ConstantPropagationPass(IR::BlockList& program);
void FlattenExtendedUserdataPass(IR::Program& program);
void ReadLaneEliminationPass(IR::Program& program);
ResourceDiscoveryList ResourceDiscoverPass(IR::Program& program, const Profile& profile);
void ResourcePatchingPass(Shader::Info& info, const ResourceDiscoveryList& sharp_usages,
                          const Profile& profile);
void CollectShaderInfoPass(IR::Program& program, const Profile& profile);
/// bbport: Info::rt_alpha, the alpha test RT shadow rays reproduce (docs/RT_SHADOWS.md).
void RtAlphaAnalysisPass(IR::Program& program);
/// bbport: Info::rt_albedo, the G-buffer albedo of a pixel shader as tint * texture
/// (docs/RT_SHADOWS.md, "Textures at ray hits"); logged as `RT albedo:`.
void RtAlbedoAnalysisPass(IR::Program& program);
/// bbport: recognises the game's tiled light shaders and records their light buffer, light
/// count and lobe family in the shader info (path tracing's light records; rt_lamp_pass.cpp).
void RtLampPass(IR::Program& program);
/// bbport: Info::rt_batch, an instanced map batch's record and matrix buffers, read from the
/// vertex shader's IR (rt_batch_placement_pass.cpp; the RT capture's per-instance placements,
/// docs/RT_SHADOWS.md).
void RtBatchPlacementPass(IR::Program& program);
/// bbport: Info::rt_skin_bones, the bones a vertex shader blends per vertex
/// (rt_skinning_pass.cpp; skinned draws are traced live, docs/RT_SHADOWS.md).
void RtSkinningPass(IR::Program& program);
void LowerBufferFormatToRaw(IR::Program& program);
void LowerUserClipPlanes(IR::Program& program, const RuntimeInfo& runtime_info);
void LowerFp64ToFp32(IR::Program& program);
void RingAccessElimination(const IR::Program& program, const RuntimeInfo& runtime_info);
void TessellationPreprocess(IR::Program& program, RuntimeInfo& runtime_info);
void HullShaderTransform(IR::Program& program, const RuntimeInfo& runtime_info);
void DomainShaderTransform(const IR::Program& program, const RuntimeInfo& runtime_info);
void SharedMemoryBarrierPass(IR::Program& program, const RuntimeInfo& runtime_info,
                             const Profile& profile);
void SharedMemorySimplifyPass(IR::Program& program, const Profile& profile);
void SharedMemoryToStoragePass(IR::Program& program, const RuntimeInfo& runtime_info,
                               const Profile& profile);

} // namespace Shader::Optimization
