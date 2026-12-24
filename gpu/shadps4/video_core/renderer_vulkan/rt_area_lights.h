// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: lights placed from the menu (docs/RT_SHADOWS.md, "Placed lights" and "Lights per
// area"): lights the game bakes or leaves out, put where a right-click met the scene. They are
// the areas' light records in the per-area store (RtAreaSettings, rt_areas.txt). A light
// belongs to the area it was placed in (RtGeometryCache::Map, as for the sun and sky marks);
// area 0 holds those placed while the area was unknown, and its lights serve every area.
// Two kinds:
//  - a light kept with the mesh it was placed on (a candle's flame): it comes and goes with that
//    mesh, like the game's lamps;
//  - a long distance light: a key light for far geometry (a lit spire across the valley). It is
//    not kept with a mesh but shines whenever its area is the one being played, and RtBounce
//    gives it a slot in the lamp table before every other lamp, however far it is.
// A light of either kind can be an area light (a lit rectangle) or a beam (a rectangle that
// shines as a window light does; docs/RT_SHADOWS.md, "Placed beams").
// The menu's Placed lights block edits them live and saves when a slider is let go. RtBounce adds
// them to its lamps (Lights). CPU only.
#pragma once

#include <array>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/rt_area_settings.h"
#include "video_core/renderer_vulkan/rt_mesh_marks.h"

namespace Vulkan {

class RtGeometryCache;

class RtAreaLights {
public:
    using Light = RtAreaSettings::Light;

    /// A light placed at the right-clicked point sits this far (m) from the surface toward the
    /// camera, off the clicked mesh.
    static constexpr float SurfaceGap = 0.03f;
    /// The picked point selects the light placed nearest it within this distance (m), for the
    /// menu's sliders to edit.
    static constexpr float Select = 0.15f;
    /// How far (m, each way on each world axis) the menu's offset controls move a light from
    /// the point it was placed at, and the bounds of its reach (m), for a light kept with a
    /// mesh and for a long distance light.
    static constexpr float OffsetMax = 16.0f, DistantOffsetMax = 1000.0f;
    static constexpr float ReachMin = 0.5f, ReachMax = 30.0f;
    static constexpr float DistantReachMin = 5.0f, DistantReachMax = 2000.0f;
    /// A new long distance light starts this share of its reach off the clicked surface, toward
    /// the camera (at most half the way to it): on the surface itself it would light the
    /// clicked face only at a grazing angle. Its offset holds the pull, so the menu moves it on.
    static constexpr float DistantPull = 0.25f;
    /// The long distance lights of one area (with area 0's) that get a lamp table slot before
    /// every other lamp (RtBounce); the menu places no more than this.
    static constexpr u32 DistantMax = 16;
    /// An area light's width and height bounds (m): a light kept with a mesh (a window, a
    /// lit doorway), and a long distance light (a whole sky-lit facade).
    static constexpr float PanelMin = 0.05f, PanelMax = 20.0f, DistantPanelMax = 400.0f;
    /// A beam's reach (m) when it is kept with a mesh: a hall's length, not a candle's.
    static constexpr float BeamReachMax = 200.0f;

    /// Takes over the "placed-light" lines an older rt_mesh_marks.txt may still hold, as area
    /// 0's lights. Construct before RtMeshMarks reads that file.
    RtAreaLights(RtAreaSettings& store, const RtGeometryCache& cache);

    /// Each frame before path tracing (outside rendering): handles the menu's request
    /// (BbSettings rt_pin_action), matches the area's lights to the cache's entries, and
    /// publishes the picked light and the counts for the menu.
    void Record();
    /// This frame's placed lights for RtBounce's lamps: the area's (and area 0's) long distance
    /// lights, and the lights kept with a mesh in the scene that is bounded, not evicted, not
    /// animated, not gone and not on probation. A placement lights once, however many entries
    /// hold it; a mesh replaced by another detail level keeps its lights.
    [[nodiscard]] std::vector<RtMeshMarks::PointLightAt> Lights() const;

private:
    /// A light of the store: its area's map and its index among that area's lights. Valid
    /// until the store's LightsVersion changes.
    struct Ref {
        u32 map = 0;
        u32 index = 0;
    };
    /// The active lights kept with one mesh.
    struct Group {
        std::string key; ///< RtMeshMarks::PlacementKeyOf
        std::vector<Ref> lights;
    };
    [[nodiscard]] Light* At(const Ref& ref) const;
    /// The light with this id in any area (null: none) and where it is kept.
    Light* Find(int id, Ref* ref = nullptr) const;
    /// Rebuilds the active lights (area 0's and the area's): by mesh, and the long distance ones.
    void Rebuild();
    void TakeOverFromMeshMarks();
    void Requests(int picked);
    void Publish(int picked);

    RtAreaSettings& store;
    const RtGeometryCache& cache;
    u32 area = 0; ///< the last known area (RtGeometryCache::Map)
    std::vector<Group> groups;
    std::unordered_map<std::string, int> group_of; ///< placement key -> its group
    std::vector<Ref> distant;
    /// Per cache entry: the group of its placement (-1: none), and what that was decided on
    /// (its slot's admission and whether its box is known: the placement key's inputs).
    std::vector<int> entry_group;
    std::vector<u64> entry_states;
    u32 built_version = ~0u, built_area = ~0u;
    u64 built_generation = ~0ull;
    u32 log_lines = 0;
};

} // namespace Vulkan
