// SPDX-FileCopyrightText: Copyright 2026 IFreemz, bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// bbport: NVIDIA DLSS Super Resolution through the optional bbport_dlss.dll bridge (gpu/
// dlss_bridge, MIT), loaded at run time from next to bb-probe.exe together with NVIDIA's
// nvngx_dlss.dll. The port itself contains no NVIDIA code; without the DLLs, on other GPUs or
// with BB_DLSS=0 nothing changes. Adapted from IFreemz/shadPS4-Bloodborne-DLSS-FSR
// (vk_dlss_ngx).

#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Dlss {
public:
    /// The process-wide instance, or null when the DLLs are absent or BB_DLSS=0.
    static Dlss* Get();
    ~Dlss();

    /// Instance and device creation: adds what NGX needs (or disables DLSS when it is missing).
    void AppendInstanceExtensions(std::vector<const char*>& enabled);
    void AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical,
                                std::vector<const char*>& enabled);
    /// After the device exists.
    void Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device);
    /// The device could not be made with DLSS's extensions: DLSS stays off this run.
    void Disable(const std::string& reason);
    void Shutdown();

    [[nodiscard]] bool Available() const;
    /// Whether DLSS Ray Reconstruction, the path tracer's denoiser, can run (nvngx_dlssd.dll,
    /// GPU, driver). See docs/RT_SHADOWS.md, "DLSS Ray Reconstruction".
    [[nodiscard]] bool RayReconstructionAvailable() const;
    /// Whether Ray Reconstruction takes Guides::specular_hit_distance. An older bridge (ABI
    /// below 4) ignores the guide.
    [[nodiscard]] bool SpecularHitDistanceTaken() const;
    /// Why DLSS cannot run on this system (empty when it can, or before device creation).
    [[nodiscard]] std::string Problem() const;

    struct Resource {
        vk::Image image;
        vk::ImageView view;
        vk::Format format;
        vk::ImageAspectFlags aspect;
        u32 width, height;
    };
    struct FeatureDesc {
        u32 input_width, input_height, output_width, output_height;
        int quality;
        bool hdr;
        bool ray_reconstruction = false; ///< Ray Reconstruction instead of Super Resolution
        bool operator==(const FeatureDesc&) const = default;
    };
    /// Ray Reconstruction's guide images (render size): linear diffuse albedo, specular
    /// albedo, world-space normals, linear roughness (.r).
    struct Guides {
        Resource diffuse_albedo, specular_albedo, normals, roughness;
        /// Optional R16F or R32F image (null: none). Per pixel, the world distance from the
        /// surface to its reflection ray's hit, 65504 for the sky. It comes with the matrices
        /// of the camera the frame was drawn with, as row vectors (v * m): world to view, and
        /// view to D3D clip space (y up, depth 0 at the near plane) without the jitter. Ray
        /// Reconstruction derives the reflections' motion from them.
        Resource specular_hit_distance{};
        std::array<float, 16> world_to_view{}, view_to_clip{};
    };
    struct Frame {
        Resource color, depth, motion, output;
        float jitter_x, jitter_y;
        bool reset;
        float frame_ms;
        float sharpness;
        const Guides* guides = nullptr; ///< required by a Ray Reconstruction feature
    };

    /// DLSS quality mode for an output/render size ratio (0 DLAA .. 4 Ultra Performance).
    static int QualityForScale(float scale);
    [[nodiscard]] bool HasFeature(const FeatureDesc& desc) const;
    /// Records the feature creation. The GPU must be done with the previous one.
    bool CreateFeature(vk::CommandBuffer command, const FeatureDesc& desc);
    bool Evaluate(vk::CommandBuffer command, const Frame& frame);
    void ReleaseFeature();

    // DLSS Frame Generation (nvngx_dlssg.dll, GeForce RTX 40 and newer).

    /// Frames it can generate per pair of rendered frames: 0 none, 1 (2x), 3 (4x, RTX 50).
    [[nodiscard]] int FrameGenMaxCount() const;
    struct FrameGenDesc {
        u32 width, height; ///< backbuffer
        vk::Format format;
        u32 render_width, render_height; ///< depth and motion vectors
        bool operator==(const FrameGenDesc&) const = default;
    };
    struct FrameGenFrame {
        Resource backbuffer, depth, motion, output; ///< General layout
        Resource hudless; ///< the backbuffer before the UI, General; image null when none
        float jitter_x, jitter_y;
        float camera_near, camera_far, camera_fov;
        bool depth_inverted;
        /// Row-vector clip-space matrices; without them a still camera is assumed.
        bool has_matrices;
        std::array<float, 16> view_to_clip, clip_to_prev_clip, prev_clip_to_clip;
        bool reset;
        u32 count, index; ///< generated frames for this pair, and which one (1-based)
    };
    [[nodiscard]] bool HasFrameGen(const FrameGenDesc& desc) const;
    /// Whether any Frame Generation feature is held (whatever its size).
    [[nodiscard]] bool FrameGenHeld() const;
    /// Records the feature creation. The GPU must be done with the previous one.
    bool CreateFrameGen(vk::CommandBuffer command, const FrameGenDesc& desc);
    bool EvaluateFrameGen(vk::CommandBuffer command, const FrameGenFrame& frame);
    void ReleaseFrameGen();

private:
    Dlss();
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
