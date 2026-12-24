// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: opaque foliage votes and the mesh under the cursor (rt_foliage.comp; docs/RT_SHADOWS.md,
// "Leaves in path tracing", "Mesh marks"). Leaf geometry drawn like walls (the ivy) is learned
// per cache entry from what the camera sees; path tracing lets light through it like leaves. The
// menu's Mesh marks act on the mesh under the cursor found here; while the menu is open the picked
// mesh's pixels go into a mask the menu tints the picture with (BbMeshHighlight).
#pragma once

#include <array>
#include <memory>

#include "common/types.h"
#include "video_core/renderer_vulkan/rt_scene_image.h"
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
class RtGeometryCache;
struct RtBuffer;

class RtFoliage {
public:
    RtFoliage(const Instance& instance, Scheduler& scheduler,
              VideoCore::TextureCache& texture_cache, Runtime& runtime, RtGeometryCache& cache);
    ~RtFoliage();

    /// The probed pixel of a `width` x `height` scene for the menu cursor at (u, v) (shares of
    /// the frame; negative: none): {-1, -1} when there is none.
    static std::array<s32, 2> ProbePixel(float u, float v, u32 width, u32 height);

    struct Images {
        VideoCore::ImageId depth;
        VideoCore::ImageId albedo; ///< G-buffer 2
    };
    struct Options {
        float probe_u = -1.0f, probe_v = -1.0f; ///< the menu's cursor (shares; < 0: none)
        /// BbSettings::rt_pick_target: 1 the nearest mesh on the ray, cut-outs solid; 2 the
        /// pick stays where it was (the right-click moves the sprite probe only).
        int pick_target = 0;
        /// The picked mesh to mask for the menu's tint (a cache entry; -1: none).
        int highlight = -1;
        /// The RT scene and the alpha test (the probe finds alpha-tested meshes too).
        vk::AccelerationStructureKHR tlas{};
        vk::Buffer alpha_table{};
        vk::ImageView alpha_view{};
        vk::Sampler alpha_sampler{};
        /// RtGeometryCache::Generation: a new area's entries start their foliage votes over.
        u64 generation = 0;
    };
    /// Opaque foliage votes per cache entry (rt_foliage.comp FoliageVotes, uvec2 each): the
    /// buffer's device address (0: none, before the first Record), for path tracing's leaves.
    [[nodiscard]] u64 FoliageVotesAddress() const noexcept;
    /// After the G-buffer (outside rendering). False (nothing recorded) when an input is
    /// missing or does not fit.
    bool Record(const Images& images, const CameraMotion::View& view, const Options& options);

private:
    struct PushConstants;
    /// The mask's image: this size whatever the scene's, so the menu's view of it never changes.
    static constexpr u32 MaskWidth = 3840, MaskHeight = 2160;
    /// The picked mesh's pixels and the line round them into the mask (rt_foliage.comp
    /// HIGHLIGHT), with the vote pass's camera and depth.
    void RecordHighlight(vk::CommandBuffer cmdbuf, const PushConstants& vote_push,
                         vk::ImageView depth_view, const CameraMotion::View& view,
                         const Options& options);
    bool ReserveMask();
    /// rt_foliage.comp Stats, in u32 words.
    static constexpr u32 StatsWords = 16;
    /// Every ~300 records: the votes decided and the probed mesh (`RT foliage:` log lines).
    void Report(const std::array<u32, StatsWords>& s);
    /// Every ~30 records: the mesh under the menu's cursor (or the right-clicked one) and the
    /// point the camera sees on it, for the menu's Mesh marks and placed lights (BbSettings
    /// rt_probe_entry*, rt_probe_hit*).
    void PublishProbe(const std::array<u32, StatsWords>& s);
    /// With the stats: the entries met in front of the game's surface since the last clear
    /// (rt_foliage.comp PhantomVotes) go to the cache (RtGeometryCache::NoteNotInPicture).
    void ReadPhantoms();

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    RtSceneImages scene_images; ///< the depth and albedo as bound: reduced proxies or native
    vk::UniqueDescriptorSetLayout layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;
    vk::UniqueDescriptorSetLayout highlight_layout;
    vk::UniquePipelineLayout highlight_pipeline_layout;
    vk::UniquePipeline highlight_pipeline;
    struct Mask {
        vk::Image image{};
        VmaAllocation allocation{};
        vk::UniqueImageView view;  ///< as rt_foliage.comp writes it
        vk::UniqueImageView tint;  ///< as the menu draws it: white, the mask its alpha
        u32 width = 0, height = 0; ///< the scene size it was last cleared for
        bool failed = false;
    } mask;
    std::unique_ptr<RtBuffer> stats; ///< rt_foliage.comp Stats (host visible)
    RtGeometryCache& cache;
    std::unique_ptr<RtBuffer> votes;    ///< rt_foliage.comp FoliageVotes
    std::unique_ptr<RtBuffer> phantoms; ///< rt_foliage.comp PhantomVotes (host visible)
    bool clear_phantoms = true;
    u64 phantoms_since = 0; ///< the cache frame of their last clear
    u32 probe_phantoms = 0; ///< the probed entry's phantom votes at the last read
    u64 votes_generation = ~0ull;
    bool clear_stats = true;
    u64 stats_tick = 0;
    u64 records = 0, next_report = 300, next_publish = 30;
    std::array<s32, 2> reported_probe{-1, -1};
    CameraMotion::View last_view{}; ///< the camera the probe was recorded with (the box outline)
    u32 last_width = 0, last_height = 0;
    bool warned = false;
};

} // namespace Vulkan
