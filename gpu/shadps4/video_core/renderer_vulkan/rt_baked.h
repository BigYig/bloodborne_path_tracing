// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's baked light, before the ambient pass (PS 3fe9e964) reads it from the
// G-buffer: G4.rgb baked diffuse (lightmaps, character probes), gbuf5.w the sun's share of it,
// gbuf5.rgb baked specular. Measures it (statistics of a sample grid, `RT baked:` log lines)
// and, for debugging, hides it (rt_baked.comp). The RT GI and reflection modes write these
// channels at the same point.
#pragma once

#include <array>
#include <map>
#include <memory>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_camera_motion.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;
struct RtBuffer;

class RtBaked {
public:
    RtBaked(const Instance& instance, Scheduler& scheduler, VideoCore::TextureCache& texture_cache,
            Runtime& runtime);
    ~RtBaked();

    /// The sun pass: the directional lights (sun or moon, fill) per material class, from a table
    /// of 18 vec4 per class in its buffer 0, indexed by its image 0's alpha x 255.
    static constexpr u32 SunShader = 0xd92266b9u;
    static constexpr u32 SunTableFloats = 72; ///< per material class
    static constexpr u32 CameraLightMaxClasses = 256;
    // Four legacy rows followed by three camera-light rows per material class.
    static constexpr u32 SunLightBytes = (4 + 3 * CameraLightMaxClasses) * 4 * sizeof(float);
    /// What RT GI needs of the sun pass's table (rt_baked.comp SCAN).
    struct SunScan {
        bool enabled = false;     ///< find the sun's colour (GI modes)
        bool remove_fill = false; ///< switch the world's fake fill light off (full RT GI)
        /// Switch the player's camera-relative light off (full RT GI, rt_gi_camera_light_off).
        bool remove_camera_light = false;
        std::array<float, 3> sun{}; ///< toward the sun (world), the G-buffer constants'
        bool main_view = false;
    };
    /// The sun pass's buffer 0, as it is bound (before the draw, outside rendering): its guest
    /// memory (`guest`, stale: it can read zeros) and its GPU buffer. While measuring, the GPU
    /// table is copied back for the report of the same frame; with `scan`, rt_baked.comp SCAN
    /// reads (and edits) it.
    void NoteSunTable(const float* guest, u64 bytes, vk::Buffer buffer, u64 offset,
                      const SunScan& scan);
    /// The SCAN result (vec4 sun colour, a = 1 once found; vec4 fill removed, a = classes
    /// edited), for rt_bounce.comp; null before the first scan.
    [[nodiscard]] vk::Buffer SunLight() const;
    [[nodiscard]] u32 CameraLightClasses() const { return camera_light_classes; }
    void InvalidateCameraLight() { camera_light_classes = 0; }

    /// The final combine (docs/RT_SHADOWS.md, "A1 probe"): distance and height fog per material
    /// class (the same class image as the sun pass), 6 vec4 per class in its buffer 0: 1 fog
    /// colour (w: blend toward the scene's luminance), 2 distance fog (x amount, y start,
    /// z density), 3 height fog (x amount, y height, z rate, w camera offset), 4 its colour.
    static constexpr u32 FogShader = 0x32e47788u;
    static constexpr u32 FogTableFloats = 24; ///< per material class
    /// The final combine's buffer 0, as it is bound: like NoteSunTable, copied back from the GPU
    /// while measuring (its guest memory reads zeros).
    void NoteFogTable(const float* guest, u64 bytes, vk::Buffer buffer, u64 offset);

    void OnFrameStart() {
        ++frame;
        sun_binds = 0;
        fog_binds = 0;
        camera_light_classes = 0;
    }

    /// The G-buffer images the ambient pass reads (slots of the G-buffer draws).
    struct GBuffer {
        VideoCore::ImageId albedo; ///< slot 2, R8G8B8A8 sRGB
        VideoCore::ImageId g4;     ///< slot 4, B10G11R11: baked diffuse light
        VideoCore::ImageId g5;     ///< slot 5, R16G16B16A16 float: baked specular, sun share
        VideoCore::ImageId classes; ///< the sun pass's image 0: alpha x 255 = material class
    };
    struct Options {
        bool hide_diffuse = false;  ///< zero G4.rgb
        bool hide_specular = false; ///< zero gbuf5.rgb
        bool measure = false;       ///< sample and log statistics every ~2 seconds
        float probe_u = -1.0f, probe_v = -1.0f; ///< probed pixel (0-1; < 0: the centre)
    };
    /// Before the ambient draw (outside rendering). `sun` toward the sun (world), `sun_scale`
    /// c[76..78] of the scene constants.
    void Record(const GBuffer& gbuffer, VideoCore::ImageId mask, VideoCore::ImageId depth,
                const CameraMotion::View& view, std::array<float, 3> sun,
                std::array<float, 3> sun_scale, const Options& options);


private:    bool Reserve(u32 samples);
    struct TableCopy;
    /// Copies a GPU table back into `ring`'s slot for this frame (`capacity` bytes at most).
    void CopyTable(std::array<TableCopy, 4>& ring, vk::Buffer buffer, u64 offset, u64 table_bytes,
                   u64 capacity);
    /// The fog of the material classes on screen (`RT fog:` lines), from the sampled frame's copy.
    void ReportFog(const TableCopy* copy, const std::map<u32, u32>& classes, u32 surfaces,
                   const std::map<u32, float>& class_distance);
    void ScanSunTable(vk::Buffer buffer, u64 offset, u64 classes, const SunScan& scan);
    /// The statistics of a finished sample grid (`RT baked:` lines).
    void Report();

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    bool ready = false;
    vk::UniqueDescriptorSetLayout sample_layout, edit_layout;
    vk::UniquePipelineLayout sample_pipeline_layout, edit_pipeline_layout;
    vk::UniquePipeline sample_pipeline, edit_pipeline;
    vk::UniqueDescriptorSetLayout scan_layout;
    vk::UniquePipelineLayout scan_pipeline_layout;
    vk::UniquePipeline scan_pipeline;
    std::unique_ptr<RtBuffer> sun_light; ///< SCAN's result (host visible: logged)
    u32 camera_light_classes = 0;
    u64 scans = 0, next_scan_report = 0;
    std::unique_ptr<RtBuffer> samples; ///< host visible
    u32 capacity = 0;                  ///< samples
    std::array<s32, 2> pending_grid{};

    // The grid in flight: recorded at `pending_tick`, read once the GPU is past it.
    u64 pending_tick = 0;
    u32 pending_count = 0;
    std::array<s32, 2> pending_probe{};
    std::array<float, 3> pending_sun{}, pending_scale{};
    u64 records = 0, next_sample = 0;
    bool warned = false;
    bool measuring = false;              ///< the last Record measured: keep the sun table
    std::vector<float> sun_table;        ///< the last NoteSunTable (guest), whole classes
    u64 sun_guest_nonzero = 0;           ///< nonzero floats in it
    u64 frame = 0, pending_frame = 0;
    u32 sun_binds = 0, sun_binds_last = 0; ///< sun pass binds this frame, the last frame
    /// GPU copies of the table, one per frame in a ring.
    struct TableCopy {
        std::unique_ptr<RtBuffer> buffer;
        u64 frame = 0, tick = 0, bytes = 0;
    };
    std::array<TableCopy, 4> table_copies;
    std::map<u32, std::vector<float>> logged_classes; ///< entries logged, by class
    // The final combine's fog table (NoteFogTable), copied like the sun table.
    std::array<TableCopy, 4> fog_copies;
    u32 fog_binds = 0, fog_binds_last = 0;
    u64 fog_guest_nonzero = 0, fog_guest_classes = 0;
    std::map<u32, std::vector<float>> logged_fog; ///< fog entries logged, by class
};

} // namespace Vulkan
