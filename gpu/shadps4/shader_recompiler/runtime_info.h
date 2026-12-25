// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <span>
#include "common/types.h"
#include "shader_recompiler/frontend/tessellation.h"
#include "video_core/amdgpu/pixel_format.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/amdgpu/regs_vertex.h"

namespace Shader {

enum class HwStage : u32 {
    Fragment,
    Vertex,
    Geometry,
    Export,
    Hull,
    Local,
    Compute,
};

// Vertex intentionally comes after TCS/TES due to order of compilation
enum class SwStage : u32 {
    Fragment,
    TessellationControl,
    TessellationEval,
    Vertex,
    Geometry,
    Compute,
    NumLogicalStages
};

constexpr u32 MaxStageTypes = static_cast<u32>(SwStage::NumLogicalStages);
constexpr auto MaxEmulatedClipDistances = 4u;

constexpr HwStage StageFromIndex(size_t index) noexcept {
    return static_cast<HwStage>(index);
}

enum class Output : u8 {
    None,
    PointSize,
    EdgeFlag,
    KillFlag,
    GsCutFlag,
    RenderTargetIndex,
    ViewportIndex,
    CullDist0,
    CullDist1,
    CullDist2,
    CullDist3,
    CullDist4,
    CullDist5,
    CullDist6,
    CullDist7,
    ClipDist0,
    ClipDist1,
    ClipDist2,
    ClipDist3,
    ClipDist4,
    ClipDist5,
    ClipDist6,
    ClipDist7,
};
using OutputMap = std::array<Output, 4>;

struct SwVertexRuntimeInfo {
    u32 step_rate_0;
    u32 step_rate_1;
    u16 vertex_sgpr_offset{};
    u16 instance_sgpr_offset{};
    bool tess_emulated_primitive{};

    bool operator==(const SwVertexRuntimeInfo& other) const noexcept = default;
};

/// bbport: object motion vectors for temporal upscaling. G-buffer vertex shaders store their
/// clip-space positions per referenced vertex and read the previous frame's; the
/// fragment shader writes the screen-space difference to an extra color attachment.
struct MotionVectors {
    static constexpr u32 ParamSlots = 1 + 4 * 8192;
    static constexpr u32 PositionsPerHalf = 4u << 20;
    static constexpr u32 PositionSlots = 1 + 2 * PositionsPerHalf;
    static constexpr u32 ParamDescriptorSet = 1, ParamBinding = 0;
    static constexpr u32 SafeCurrentLocation = 24, SafePreviousLocation = 25;
    // Fixed before motion pipelines are compiled; the ordinary setting still enables OMV.
    static inline bool storage_buffers = false;
    static constexpr u32 CurrentLocation = 30;  ///< varying: current clip position
    static constexpr u32 PreviousLocation = 31; ///< varying: previous clip position, z = valid
    static constexpr u32 Output = 7;            ///< color attachment index
    /// Per-draw parameters (u32x4: store base, load base, vertices per instance, flags) and
    /// the position array (vec4 per vertex; element 0 is scratch), fixed for the session.
    static inline u64 params_address = 0;
    static inline u64 positions_address = 0;
    /// bbport: the BDA vertex shaders read the two addresses from specialization constants,
    /// given when the pipeline is made (GraphicsPipeline): the SPIR-V is then the same in
    /// every session, so the pipeline cache can preload motion pipelines. The defaults only
    /// keep the two constants apart (SPIR-V declarations with equal values are merged).
    static constexpr u32 ParamsSpecId = 900, PositionsSpecId = 901;
    static constexpr u64 ParamsSpecDefault = 0x100, PositionsSpecDefault = 0x200;
    static constexpr u32 FlagStore = 1;
    static constexpr u32 FlagLoad = 2;
    /// Motion uses the low 16 bits of PushData::motion_param, RtCapture the high 16 bits.
    static constexpr u32 ParamMask = 0xffff;
};

/// bbport: ray tracing geometry capture (docs/RT_SHADOWS.md, Phase 2). Vertex shaders of
/// G-buffer and depth-only draws store their clip positions by buffer device address when the
/// draw's RT parameter index (PushData::motion_param >> 16) is not zero.
struct RtCapture {
    static constexpr u32 ParamShift = 16;
    /// Per-draw parameters (two u32x4: store base, vertices per instance, instances, 0 and
    /// first vertex, first instance, 0, 0) and the clip positions (vec4 per vertex), fixed for
    /// the session.
    static inline u64 params_address = 0;
    static inline u64 positions_address = 0;
    /// Alpha-tested draws (docs/RT_SHADOWS.md, "Foliage") also store up to four outputs, the
    /// inputs of an albedo program (texture coordinates, vertex alpha). The second u32x4 then
    /// holds first vertex, first instance, attribute base (in vertices) and AttributeEnable |
    /// output a | output b << 8; the first u32x4's w holds output c | output d << 8.
    /// AttributeNone marks an unused output. Four vec4 per vertex at attributes_address.
    static inline u64 attributes_address = 0;
    static constexpr u32 AttributeEnable = 0x80000000u;
    static constexpr u32 AttributeNone = 0xffu;
};

/// bbport: marked sprites (docs/RT_SHADOWS.md, "Smoke and mist lit by path tracing",
/// "Volumetric fog"; RtSpriteMarks). The game's particle pixel shaders do no lighting: their
/// colour is texture * vertex colour * a constant. They are compiled with an epilogue
/// (emit_spirv_special.cpp, ParticleEpilogue) that acts on a draw by its mode, which
/// RtBounce::ParticleLightMode picks from its sprite texture's mark:
/// - none: the sprite stays as the game draws it (mode 0, the epilogue branches around
///   everything), or is lit as below when it covers what is behind it.
/// - mist: the volumetric fog replaces the sprite. Its fragments feed the fog's presence
///   volume (ModeSplat) and are left out of the picture (ModeInvisible).
/// - relit: the sprite keeps its shape and takes the path-traced light around it, from the
///   fog's froxels where they hold light and from the light volume (1 m cells, RtBounce's
///   FINAL PATH and PARTICLE_VOLUME) elsewhere. It can also feed fog of its own (ModeSplat).
/// - lit: the light as for relit, without fog.
/// - kept: always as the game draws it.
struct ParticleLight {
    /// Fragment variant for panes sharing the light volume with sprites.
    static constexpr u8 PaneShader = 2;
    /// The additive overlay can report a texture hit but never receives sprite lighting.
    static constexpr u8 OverlayShader = 3;
    /// Additive indirect sprites use their original colour to test fragment visibility.
    static constexpr u8 IndirectShader = 4;
    /// The draw's mode is PushData::motion_param's low byte. Bits 8-15 carry the sprite
    /// texture's slot this frame, by which the smoke probe and the debug colours name textures.
    /// Below MistSlots it is a mist mark's index (its row in the header's amount table); from
    /// MistSlots up, any other texture's place in the frame's list.
    static constexpr u32 ModeMask = 0xFF;
    static constexpr u32 SlotShift = 8;
    static constexpr u32 SlotMask = 0xFF;
    static constexpr u32 MistSlots = 16;
    /// The texture is marked mist.
    static constexpr u32 ModeMist = 1;
    /// The sprite is lit: each fragment is multiplied by the light around it over the
    /// reference.
    static constexpr u32 ModeRelit = 2;
    /// One fragment in 16 (a 4 x 4 stipple) feeds the fog in the cell it lies in (a uvec4 per
    /// cell). Mist adds its alpha times its mark's amount, as a sum scaled by 256 in x and a
    /// count in y, or, in the sprites' shape (the header's FogFeedOffset), as an opacity per
    /// metre in z: alpha times the fragment block's area over the cell's volume, fixed point
    /// scaled by 2^20. Relit smoke always adds its opacity per metre, in w.
    static constexpr u32 ModeSplat = 4;
    /// Mist drawn with colour and alpha 0 inside the volume's window, where the fog replaces
    /// it, fading back to the game's own over 8 cells beyond the window's faces.
    static constexpr u32 ModeInvisible = 8;
    /// An unmarked draw while the menu's smoke probe is armed: the epilogue runs only for the
    /// probe, so the menu can list the texture; the colour stays the game's.
    static constexpr u32 ModeProbe = 16;
    /// Debug: the sprite painted flat. White for mist the fog replaces, pink for a lit sprite,
    /// a hue per texture for any other.
    static constexpr u32 ModeDebug = 32;
    /// Mark occupied world cells in the indirect sprite's fog hint buffer.
    static constexpr u32 ModeHintCells = 64;
    /// Clear the indirect sprite's final colour and alpha everywhere.
    static constexpr u32 ModeHideOutput = 128;

    /// The buffer, fixed for the session: the header, two light halves written in turn (a
    /// vec4 per cell: light rgb, w = confidence), then RtBounce's regions (rt_bounce.h).
    static inline u64 address = 0;
    /// The fragment shader marks occupied light cells for the mist height map.
    static inline u64 hint_cells_address = 0;
    static constexpr u32 HintCellCount = 96 * 32 * 96;
    /// The header's rows, 16 B each. RtBounce writes them every frame; VolumeHeader in
    /// rt_bounce.comp reads the first nine.
    static constexpr u32 DimsOffset = 0;      ///< u32: cells x, y, z, the light half written
    static constexpr u32 WindowOffset = 16;   ///< the window's first cell (world cells), cell size
    static constexpr u32 ScalesOffset = 32;   ///< 1 / light reference, largest factor, light colour
    static constexpr u32 InvViewOffset = 48;  ///< three rows: view -> world
    static constexpr u32 ProjOffset = 96;     ///< projection: x, y scale, z scale, offset
    static constexpr u32 ScreenOffset = 112;  ///< the picture's size, the jitter (pixels)
    static constexpr u32 PreviousOffset = 128; ///< the last resolve's first cell, 1 = held
    /// x = 1: the mist's fog keeps the sprites' shape (FOG_SHAPE in rt_bounce.comp reads the
    /// mist's splats from z, not x and y).
    static constexpr u32 FogFeedOffset = 144;
    /// u32: the smoke probe's pixel x, y (~0: none) and the stats buffer's address lo, hi.
    static constexpr u32 ProbeOffset = 160;
    /// MistSlots f32: the mist marks' fog amounts by slot.
    static constexpr u32 MistAmountsOffset = 176;
    /// The fog's froxel grid: tile size (pixels), slice count, near and far depth (m; the
    /// slices are exponential between them).
    static constexpr u32 FroxelGridOffset = 240;
    /// u32: the address (lo, hi) of last frame's froxels after FOG_INTEGRATE's screen-space
    /// tent, and their count (0: no fog ran, only the light volume is used). A vec4 each: rgb
    /// the light scattered per metre (light * density * the fog's colour), w the density
    /// (0: empty).
    static constexpr u32 FroxelLightOffset = 256;
    static constexpr u32 FogColourOffset = 272; ///< 1 / the fog's colour
    static constexpr u32 HeaderBytes = 288;

    /// Froxels that relit smoke asks the fog to light: one fragment in 16 stores 1 at its
    /// froxel's u32 here, so FOG_VOLUME lights that froxel next frame even where it holds no
    /// fog of its own. FroxelCapacity entries.
    static inline u64 froxel_marks_address = 0;
    static constexpr u32 FroxelCapacity = 1u << 21;

    /// The smoke probe: the fragment at the header's probed pixel writes to RtBounce's stats
    /// buffer a count, its colour and alpha, the draw's mode and slot, whether it lies inside
    /// the volume's window, and its texture slot's bit in a set of ProbeSlotWords words
    /// (every texture drawn there, not only the last).
    static constexpr u32 ProbeCountWord = 150;
    static constexpr u32 ProbeColourWord = 151; ///< four words: rgb, alpha
    static constexpr u32 ProbeParamWord = 155;
    static constexpr u32 ProbeInsideWord = 156;
    /// A relit fragment there also records what lit it, in nine words: the fog's light (rgb)
    /// and the share the froxels supplied, the light volume's light (rgb) and its confidence,
    /// and the fragment's view depth (m).
    static constexpr u32 ProbeLightWord = 171;
    static constexpr u32 ProbeLightWords = 9;
    static constexpr u32 ProbeSlotsWord = 184;
    static constexpr u32 ProbeSlotWords = (SlotMask + 1) / 32;
};

struct HwLocalRuntimeInfo {
    u32 ls_stride;

    bool operator==(const HwLocalRuntimeInfo& other) const noexcept = default;
};

struct HwExportRuntimeInfo {
    u32 vertex_data_size;

    bool operator==(const HwExportRuntimeInfo& other) const noexcept = default;
};

struct HwVertexRuntimeInfo {
    u32 num_outputs;
    std::array<OutputMap, 3> outputs;
    bool emulate_depth_negative_one_to_one{};
    bool clip_disable{};
    u32 user_clip_plane_mask{};
    /// bbport: object motion vectors (G-buffer draws), see MotionVectors below.
    bool motion_vectors{};
    /// bbport: RT geometry capture (G-buffer and depth-only draws), see RtCapture below.
    bool rt_capture{};

    bool operator==(const HwVertexRuntimeInfo& other) const noexcept = default;
};

struct SwTessControlRuntimeInfo {
    u32 hs_output_cp_stride;
    u32 num_input_control_points;
    u32 num_threads;
    AmdGpu::TessellationType tess_type;
    bool offchip_lds_enable;
    u32 ls_stride;
    u32 hs_output_base;

    bool operator==(const SwTessControlRuntimeInfo&) const = default;

    // It might be possible for a non-passthrough TCS to have these conditions, in some dumb
    // situation. In that case, it should be fine to assume passthrough and declare some extra
    // output control points and attributes that shouldnt be read by the TES anyways
    bool IsPassthrough() const {
        return hs_output_base == 0 && ls_stride == hs_output_cp_stride && num_threads == 1;
    };

    // regs.ls_hs_config.hs_output_control_points contains the number of threads, which
    // isn't exactly the number of output control points.
    // For passthrough shaders, the register field is set to 1, so use the number of
    // input control points
    u32 NumOutputControlPoints() const {
        return IsPassthrough() ? num_input_control_points : num_threads;
    }
};

struct SwTessEvalRuntimeInfo {
    u32 hs_output_cp_stride;
    AmdGpu::TessellationType tess_type;
    AmdGpu::TessellationTopology tess_topology;
    AmdGpu::TessellationPartitioning tess_partitioning;

    bool operator==(const SwTessEvalRuntimeInfo&) const noexcept = default;
};

static constexpr auto GsMaxOutputStreams = 4u;
using GsOutputPrimTypes = std::array<AmdGpu::GsOutputPrimitiveType, GsMaxOutputStreams>;
struct HwGeometryRuntimeInfo {
    u32 num_outputs;
    std::array<OutputMap, 3> outputs;
    u32 num_invocations{};
    u32 output_vertices{};
    u32 in_vertex_data_size{};
    u32 out_vertex_data_size{};
    AmdGpu::PrimitiveType in_primitive;
    GsOutputPrimTypes out_primitive;
    AmdGpu::GsScenario mode;
    std::span<const u32> vs_copy;
    u64 vs_copy_hash;

    bool operator==(const HwGeometryRuntimeInfo& other) const {
        return num_outputs == other.num_outputs && outputs == other.outputs && num_invocations &&
               other.num_invocations && output_vertices == other.output_vertices &&
               in_primitive == other.in_primitive &&
               std::ranges::equal(out_primitive, other.out_primitive) &&
               vs_copy_hash == other.vs_copy_hash;
    }
};

enum class MrtSwizzle : u8 {
    Identity = 0,
    Alt = 1,
    Reverse = 2,
    ReverseAlt = 3,
};
static constexpr u32 MaxColorBuffers = 8;

struct PsColorBuffer {
    AmdGpu::DataFormat data_format : 6;
    AmdGpu::NumberFormat num_format : 4;
    AmdGpu::NumberConversion num_conversion : 3;
    AmdGpu::ShaderExportFormat export_format : 4;
    // GCN applies blend factors to min/max ops while Vulkan ignores them. For the self-scaled
    // pattern min/max(src*src, dst*dst) the shader squares its color output instead, keeping
    // the attachment in the squared domain end to end.
    u32 blend_self_scale : 1;
    AmdGpu::CompMapping swizzle;

    bool operator==(const PsColorBuffer& other) const = default;
};

struct HwFragmentRuntimeInfo {
    struct PsInput {
        u8 param_index;
        bool is_default;
        bool is_flat;
        u8 default_value;

        bool IsDefault() const {
            return is_default && !is_flat;
        }

        bool IsPassthrough() const {
            return is_default && is_flat;
        }

        bool operator==(const PsInput&) const noexcept = default;
    };
    AmdGpu::PsInput en_flags;
    AmdGpu::PsInput addr_flags;
    u32 num_inputs;
    std::array<PsInput, 32> inputs;
    std::array<PsColorBuffer, MaxColorBuffers> color_buffers;
    AmdGpu::ShaderExportFormat z_export_format;
    u8 num_samples{1};
    u8 mrtz_mask{};
    bool front_face_all_bits{false};
    bool dual_source_blending{false};
    bool clip_distance_emulation{false};
    /// bbport: writes the object motion vector to MotionVectors::Output.
    bool motion_vectors{false};
    /// bbport: light volume shader variant (0: plain, 1: sprite, 2: pane).
    u8 particle_light{};

    bool operator==(const HwFragmentRuntimeInfo& other) const noexcept {
        return std::ranges::equal(color_buffers, other.color_buffers) &&
               en_flags == other.en_flags && addr_flags == other.addr_flags &&
               num_inputs == other.num_inputs && z_export_format == other.z_export_format &&
               num_samples == other.num_samples && mrtz_mask == other.mrtz_mask &&
               front_face_all_bits == other.front_face_all_bits &&
               dual_source_blending == other.dual_source_blending &&
               clip_distance_emulation == other.clip_distance_emulation &&
               motion_vectors == other.motion_vectors &&
               particle_light == other.particle_light &&
               std::ranges::equal(inputs.begin(), inputs.begin() + num_inputs, other.inputs.begin(),
                                  other.inputs.begin() + num_inputs);
    }
};

struct HwComputeRuntimeInfo {
    u32 shared_memory_size;
    std::array<u32, 3> workgroup_size;
    std::array<bool, 3> tgid_enable;

    bool operator==(const HwComputeRuntimeInfo& other) const noexcept {
        return workgroup_size == other.workgroup_size && tgid_enable == other.tgid_enable;
    }
};

/**
 * Stores information relevant to shader compilation sourced from liverpool registers.
 * It may potentially differ with the same shader module so must be checked.
 * It's also possible to store any other custom information that needs to be part of shader key.
 */
struct RuntimeInfo {
    SwStage sw_stage;
    HwStage hw_stage;
    struct Properties {
        AmdGpu::FpDenormMode fp_denorm_mode32;
        AmdGpu::FpDenormMode fp_denorm_mode16_64;
        AmdGpu::FpRoundMode fp_round_mode32;
        AmdGpu::FpRoundMode fp_round_mode16_64;
        u32 num_user_data;
        u32 num_input_vgprs;
        u32 num_allocated_vgprs;
        bool operator==(const Properties&) const noexcept = default;
    } props;
    union SwInfo {
        SwVertexRuntimeInfo vs;
        SwTessControlRuntimeInfo tcs;
        SwTessEvalRuntimeInfo tes;
    } sw;
    union HwInfo {
        HwLocalRuntimeInfo ls;
        HwExportRuntimeInfo es;
        HwGeometryRuntimeInfo gs;
        HwVertexRuntimeInfo vs;
        HwFragmentRuntimeInfo fs;
        HwComputeRuntimeInfo cs;
    } hw;

    void Initialize(HwStage stage, SwStage l_stage) {
        memset(this, 0, sizeof(*this));
        this->hw_stage = stage;
        this->sw_stage = l_stage;
        if (stage == HwStage::Fragment) {
            hw.fs.num_samples = 1;
        }
    }

    bool operator==(const RuntimeInfo& other) const noexcept {
        return hw_stage == other.hw_stage && sw_stage == other.sw_stage && props == other.props &&
               HasSameSwInfo(other.sw) && HasSameHwInfo(other.hw);
    }

    // These shader variants embed addresses that are valid for the current process.
    bool EmbedsSessionAddresses() const noexcept {
        return (hw_stage == HwStage::Vertex && hw.vs.rt_capture) ||
               (hw_stage == HwStage::Fragment && hw.fs.particle_light != 0);
    }

    bool HasSameSwInfo(const SwInfo& other) const noexcept {
        switch (sw_stage) {
        case SwStage::Vertex:
            return sw.vs == other.vs;
        case SwStage::TessellationControl:
            return sw.tcs == other.tcs;
        case SwStage::TessellationEval:
            return sw.tes == other.tes;
        default:
            return true;
        }
    }

    bool HasSameHwInfo(const HwInfo& other) const noexcept {
        switch (hw_stage) {
        case HwStage::Local:
            return hw.ls == other.ls;
        case HwStage::Export:
            return hw.es == other.es;
        case HwStage::Geometry:
            return hw.gs == other.gs;
        case HwStage::Vertex:
            return hw.vs == other.vs;
        case HwStage::Fragment:
            return hw.fs == other.fs;
        case HwStage::Compute:
            return hw.cs == other.cs;
        default:
            return true;
        }
    }

    void InitFromTessConstants(Shader::TessellationDataConstantBuffer& tess_constants) {
        if (sw_stage == SwStage::TessellationControl) {
            sw.tcs.hs_output_cp_stride = tess_constants.hs_cp_stride;
            sw.tcs.ls_stride = tess_constants.ls_stride;
            sw.tcs.hs_output_base = tess_constants.hs_output_base;
        } else if (sw_stage == SwStage::TessellationEval) {
            sw.tes.hs_output_cp_stride = tess_constants.hs_cp_stride;
        }
    }
};

} // namespace Shader

template <>
struct fmt::formatter<Shader::HwStage> {
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.begin();
    }
    auto format(const Shader::HwStage stage, format_context& ctx) const {
        constexpr static std::array names = {"fs", "vs", "gs", "es", "hs", "ls", "cs"};
        return fmt::format_to(ctx.out(), "{}", names[static_cast<size_t>(stage)]);
    }
};
