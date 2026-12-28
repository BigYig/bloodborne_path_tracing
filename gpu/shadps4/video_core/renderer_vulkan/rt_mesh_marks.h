// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: mesh marks (docs/RT_SHADOWS.md, "Mesh marks"). Meshes are marked in the menu for
// special handling in the RT passes where the game's shaders do not tell what a mesh is, such
// as leaves modelled as solid geometry and drawn with the walls' pixel shader. A mark covers
// one placed mesh (its world box) or every copy of its model (shaders, triangles, vertices).
// A placed mesh's own mark states only the values that differ from its model's. Marks are kept
// in rt_mesh_marks.txt next to the settings and applied to every cache entry they match: two u32
// of mark bits per entry in a GPU buffer the RT shaders read (rt_bounce.comp `MeshMarks`).
#pragma once

#include <array>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "bbport_settings.h"
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;
class RtGeometryCache;
struct RtBuffer;

class RtMeshMarks {
public:
    /// Mark bits (rt_bounce.comp Mark*).
    /// Glass, Mirror, NotGlass: the marks alone decide what is glass. Marked glass is admitted
    /// see-through and rays pass it, a marked mirror reflects, marked not-glass is neither.
    /// Water (docs/RT_SHADOWS.md, "Water"): the mesh holds a water surface, its flat, glossy
    /// pixels; a fountain's water and stone can be one mesh.
    /// TintedWindow (docs/RT_SHADOWS.md, "Tinted windows"): the mesh stays solid and keeps its
    /// drawn look, but light crosses it tinted by its texture, and it takes a small glass-like
    /// reflection.
    /// PointLight (docs/RT_SHADOWS.md, "Point lights"): every live copy is a small lamp at the
    /// top of its box (a candle's flame), with the mark's intensity and reach. The shaders
    /// never read the bit; RtBounce adds the lamps from PointLights().
    /// Cloth (docs/RT_SHADOWS.md, "Cloth"): thin fabric, solid or cut-out. A share of the light
    /// crosses it tinted by its texture, most of it as a soft glow on its far side, and its
    /// folds take a sheen.
    /// NotMetal (docs/RT_SHADOWS.md, "Not metal"): the mesh's material is not metal, however
    /// much it reflects (building stone reflects as iron does). Sharp highlights and the Metal
    /// reflections slider leave it alone.
    static constexpr u32 Foliage = 1u, NotFoliage = 2u, Glass = 4u, Mirror = 8u,
                         NotGlass = 16u, Water = 32u, TintedWindow = 64u, PointLight = 128u,
                         Cloth = 256u, NotMetal = 512u, Hidden = 1024u;
    /// The kinds an entry's first word holds, under the sliders packed above them. The kinds
    /// from MoreShift up are in its second word, shifted down (rt_bounce.comp More*).
    static constexpr u32 FirstKinds = 0x1FFu;
    static constexpr u32 MoreShift = 9;
    /// A tinted window's light slider (how much light the panel lets into the room) is packed
    /// into the mark word's top byte as round(light * 16), 1-255; 0 means no value and reads
    /// as 1.0. rt_bounce.comp WindowScale unpacks it.
    static constexpr u32 WindowLightShift = 24;
    /// The window's diffusion slider (the share of that light the glass scatters: 1 is all
    /// soft glow, 0 a sharp tinted beam) is in bits 17-23 as 1 + round(d * 63), 1-64; 0 means
    /// no value and reads as 1.0. rt_bounce.comp WindowDiffusion unpacks it.
    static constexpr u32 WindowDiffusionShift = 17;
    /// A cloth's light-through slider is in bits 9-15 as 1 + round(x * 126), 1-127; 0 means
    /// no value. rt_bounce.comp ClothThrough unpacks it.
    static constexpr u32 ClothThroughShift = 9;
    /// A cloth's sheen slider shares the window's diffusion bits, as 1 + round(x * 126). A
    /// mesh marked both is a window. rt_bounce.comp ClothSheen unpacks it.
    static constexpr u32 ClothSheenShift = WindowDiffusionShift;
    struct Kind {
        u32 bit;
        const char* name;  ///< in the file
        const char* label; ///< in the menu
    };
    /// The kinds the menu offers, in its order (BbSettings::rt_mark_kind indexes them).
    static constexpr std::array<Kind, 11> Kinds{{
        {Foliage, "foliage", "Foliage (lets light through)"},
        {NotFoliage, "not-foliage", "Not foliage"},
        {Glass, "glass", "Glass (see-through pane)"},
        {Mirror, "mirror", "Mirror"},
        {NotGlass, "not-glass", "Not glass or mirror"},
        {Water, "water", "Water"},
        {TintedWindow, "tinted-window", "Tinted window (coloured light through)"},
        {PointLight, "point-light", "Point light (candle, small flame)"},
        {Cloth, "cloth", "Cloth (thin fabric, a little light through)"},
        {NotMetal, "not-metal", "Not metal (stone that shines as metal)"},
        {Hidden, "hidden", "Hide mesh"},
    }};
    /// A Point light's lamp sits this far above the top of its mesh's box, at the wick's flame.
    static constexpr float FlameAbove = 0.02f;
    /// A point light's default colour: the colour of the game's candle lamps, scaled so its
    /// brightest channel is 1. RtBounce::CandleBrightness times the intensity slider restores
    /// the brightness.
    static constexpr std::array<float, 3> CandleTint{1.0f, 0.56f, 0.36f};
    /// Not a kind (not in the menu or the file): the leaf shape rule's verdict on an
    /// alpha-tested sheet (RtGeometryCache::LeafShapeRule). In rt_bounce.comp AlphaLeaf a
    /// sheet is no leaf unless marked Foliage.
    static constexpr u32 SheetNotLeaf = 1u << 16;
    /// The number of cache entries the marks cover (Rt::CacheLimits::entries).
    static constexpr u32 Entries = 16384;

    RtMeshMarks(const Instance& instance, Scheduler& scheduler, const RtGeometryCache& cache);
    ~RtMeshMarks();

    /// Refresh scoped marks before visibility and foliage are decided for this frame.
    /// A light set or standing area can change without a new geometry cache.
    bool UpdateScope();
    [[nodiscard]] u64 LightingRevision() const noexcept { return lighting_revision; }

    /// Runs each frame before the RT passes that read the marks, outside rendering: applies
    /// the menu's request on the picked mesh (BbSettings rt_probe_entry), uploads the marks
    /// when they or the cache's entries changed, and gives the menu the picked mesh's marks.
    void Record();
    /// The marks per cache entry (every entry's first word, then every entry's second); null
    /// before the first Record.
    [[nodiscard]] vk::Buffer Buffer() const noexcept;
    /// The same buffer's device address (0: none).
    [[nodiscard]] u64 Address() const noexcept;
    /// For RtGeometryCache::leaf_verdict: +1 when the model is marked Foliage, -1 when Not
    /// foliage, 0 when neither.
    int LeafVerdict(u64 shader, u64 pixel_shader, u32 triangles, u32 vertices) const;
    /// Changes when the resolved marks or their cache slots change, including streamed meshes.
    [[nodiscard]] u64 EntryRevision() const noexcept { return entry_revision; }
    /// The applied marks per cache entry (the buffer's CPU copy; empty before the first
    /// Record). The glass admission reads Glass and NotGlass from it.
    [[nodiscard]] const std::vector<u32>& EntryMarks() const noexcept {
        return entry_marks;
    }
    /// Applied marks for this entry, once its current cache slot has been evaluated.
    [[nodiscard]] std::optional<u32> CurrentEntryMarks(u32 entry) const;
    /// A hidden mark applies only to the cache slot it was evaluated for.
    [[nodiscard]] bool IsHidden(u32 entry) const;
    [[nodiscard]] bool HasHidden() const;
    /// The entries' second words: the kinds from MoreShift up, shifted down.
    [[nodiscard]] const std::vector<u32>& EntryMore() const noexcept {
        return entry_more;
    }
    /// One light RtBounce adds to the game's lamps: a live copy of a mesh marked Point light
    /// (world position: FlameAbove over the top of its box), or a light placed in the menu
    /// (RtAreaLights). Holds its cache entry, intensity, colour (the colour slider times the
    /// intensity; RtBounce scales it by CandleBrightness) and reach (m, the lamp's radius).
    struct PointLightAt {
        u32 entry;
        std::array<float, 3> position;
        float intensity, reach;
        std::array<float, 3> colour;
        float size;          ///< m, the box's longest side; logged to show a mesh of many candles
        bool placed = false; ///< a placed light: stays exactly where it was put, never merged
        int placed_id = -1;  ///< placed: its menu id (RtAreaSettings::Light::id), for the markers
        bool distant = false; ///< placed: a long distance light (no mesh; `entry` unused)
        /// placed: an area light (RtAreaSettings::Light::panel), a lit rectangle of width by
        /// height (m) centred at `position`, its lit face toward `facing` (unit).
        bool panel = false;
        float width = 0.0f, height = 0.0f;
        std::array<float, 3> facing{};
        float turn = 0.0f; ///< degrees about `facing` (0: the width runs level)
        /// placed: a beam (RtAreaSettings::Light::beam). Not a lamp: RtBounce gives it a
        /// window light's slot. `spread`: degrees, its half angle.
        bool beam = false;
        float spread = 0.0f;
        float beam_tilt = 0.0f; ///< degrees down from the panel's facing
    };
    /// A tinted window's own light (docs/RT_SHADOWS.md, "Window lights"): the window shines by
    /// itself, a beam from its glass.
    struct Shine {
        bool on = false;
        float intensity = 4.0f; ///< times a candle lamp's brightness (RtBounce::CandleBrightness)
        float reach = 30.0f;    ///< m from the glass
        std::array<float, 3> colour{1.0f, 1.0f, 1.0f};
        float heading = 0.0f;  ///< degrees about the vertical: the way the beam goes
        float tilt = 20.0f;    ///< degrees below level
        float spread = 3.0f;   ///< degrees: the beam's half angle
        /// 1, 2 or 4: the beam also leaves the panes facing the other ways, the heading turned
        /// in equal steps (for one mesh holding the windows of a room's walls).
        int sides = 1;
        bool force_direction = false; ///< use the aimed direction regardless of the mesh centre
        bool operator==(const Shine&) const = default;
        /// Direction: the way the beam goes (world, unit). Aim: sets the heading and tilt from
        /// a direction.
        [[nodiscard]] std::array<float, 3> Direction() const;
        void Aim(const std::array<float, 3>& direction);
    };
    /// One window that shines: its cache entry, its box (world) and its light.
    struct WindowLightAt {
        u32 entry;
        std::array<float, 3> min, max;
        Shine shine;
    };
    /// The windows that shine in the scene: live copies only (the beam's rays must meet them).
    [[nodiscard]] std::vector<WindowLightAt> WindowLights() const;
    /// The lights of the meshes marked Point light in the scene, one per copy. A copy counts
    /// when it is bounded and not evicted, animated, gone (in view but no longer drawn) or on
    /// probation. A mesh replaced by another detail level (hidden, superseded) keeps its
    /// light. RtBounce adds them to its lamps and merges the copies, so they come and go with
    /// their meshes.
    [[nodiscard]] std::vector<PointLightAt> PointLights() const;
    /// A cache entry's placement key ("at <vertex shader> <pixel shader> <triangles> <its box
    /// in 5 cm steps>"), which names one placed mesh across runs. Empty: no such entry. The
    /// marks of one placement and the lights placed on it (RtAreaLights) are kept under it.
    [[nodiscard]] static std::string PlacementKeyOf(const RtGeometryCache& cache, u32 entry);

    /// A mark's values (BbSettings::MarkValue indexes them). A tinted window has its light
    /// slider (1.0: as WindowLight in the shader), its diffusion (1.0: all the light is the
    /// soft panel glow; 0: a sharp tinted beam) and its own light (Shine). A point light has
    /// its intensity (1.0: the candle colour), reach (m) and colour. A cloth has the share of
    /// the light it lets through, tinted by its colour, and its sheen's strength.
    static constexpr u32 Values = BbSettings::MarkValues;
    using ValueArray = std::array<float, Values>;
    /// The values of each kind, a bit per value; a colour's three are stated together.
    static constexpr u32 WindowSliders = 3u << BbSettings::MarkWindowLight;
    static constexpr u32 ShineBaseValues = 0x3FFu << BbSettings::ShineOn;
    static constexpr u32 ShineDirectionOverride = 1u << BbSettings::ShineForceDirection;
    static constexpr u32 ShineValues = ShineBaseValues | ShineDirectionOverride;
    static constexpr u32 PointValues = 0x1Fu << BbSettings::MarkPointIntensity;
    static constexpr u32 ShineColour = 7u << BbSettings::ShineR;
    static constexpr u32 PointColour = 7u << BbSettings::MarkPointR;
    static constexpr u32 ClothValues = 3u << BbSettings::MarkClothThrough;
    /// The kinds that carry values.
    static constexpr std::array<u32, 3> ValueKinds{TintedWindow, PointLight, Cloth};
    [[nodiscard]] static constexpr u32 ValuesOfKind(u32 bits) {
        return ((bits & TintedWindow) != 0 ? WindowSliders | ShineValues : 0u) |
               ((bits & PointLight) != 0 ? PointValues : 0u) |
               ((bits & Cloth) != 0 ? ClothValues : 0u);
    }
    /// The values stated together with this one: a colour's three, else itself.
    [[nodiscard]] static constexpr u32 GroupOf(u32 value) {
        return (ShineColour >> value & 1) != 0   ? ShineColour
               : (PointColour >> value & 1) != 0 ? PointColour
                                                 : 1u << value;
    }
    /// One key's marks in the file: its kind bits and the values it states itself (a bit each
    /// in `stated`; the rest hold the defaults). A value a placement's mark does not state is
    /// its model's (Resolve).
    struct Mark {
        u32 bits = 0;
        u32 stated = 0;
        ValueArray values = BbSettings::MarkDefaults;
    };
    using MarkMap = std::unordered_map<std::string, Mark>;
    /// Only known area and time pairs have local marks. Unprefixed file entries stay shared.
    using Scope = std::pair<u32, int>;
    using ScopedMarks = std::map<Scope, MarkMap>;
    static bool ReadScopedMark(const char* line, bool older, MarkMap& shared, ScopedMarks& scoped);
    static Mark Resolve(const MarkMap& shared, const MarkMap* local, const std::string& model,
                        const std::string& placement);
    static std::string FindModel(const MarkMap& layer, const std::string& model, u32 bit);
    static u32 Conflicts(u32 bits);
    /// A null local layer edits shared marks, even where an override is visible.
    static bool ChangeMark(MarkMap& shared, MarkMap* local, const std::string& model,
                           const std::string& placement, u32 bit, bool every, bool add,
                           const ValueArray& sent);
    static u32 EditValues(MarkMap& shared, MarkMap* local, const std::string& model,
                          const std::string& placement, u32 bit, bool every, const ValueArray& sent);
    /// A value as the marks keep it: within its slider's range.
    [[nodiscard]] static float Kept(u32 value, float x);
    /// Copies `fields` of `from` onto a mark. A value equal to `under` (the model's values) is
    /// left unstated, so the mark follows its model there; with `under` null, all are stated.
    static void State(Mark& mark, u32 fields, const ValueArray& from, const ValueArray* under);
    /// One "<kind> [values] <key>" line of the marks file into `marks`. `older`: a file from
    /// before "format 2", where a placed mesh's mark states every value (a missing one at its
    /// default). Null: no such kind, or a shine with values missing.
    static const Kind* ReadMark(const char* line, bool older, MarkMap& marks);
    /// The file's head and its marks, in the keys' order.
    static void WriteMarks(std::FILE* file, const MarkMap& marks, const ScopedMarks& scoped = {});
    /// In an older file a placed mesh's mark states every value; unstates those equal to its
    /// model's. Returns the number of marks changed.
    static int FollowModels(MarkMap& marks);

private:
    /// A cache entry's identity across runs: one placement (shaders, triangles, its box in 5 cm
    /// steps) or its model (shaders, triangles, vertices). Empty: no such entry.
    std::string PlacementKey(u32 entry) const;
    std::string ModelKey(u32 entry) const;
    Mark Applied(u32 entry) const;
    /// Publish the edit layer separately from what is drawn so a shared mark is still editable.
    u32 EditSelection();
    /// The marked meshes and models, for the menu (BbSettings rt_mark_count).
    void PublishCounts() const;
    /// An entry's first word: the file's marks (FirstKinds), the packed sliders and the
    /// automatic bits (SheetNotLeaf). `more`: its second word.
    u32 BitsOf(u32 entry, u32& more) const;
    /// What an entry's marks depend on besides the file: its slot's admission (serial), its box
    /// (placement keys), its shape verdict. A change re-applies that entry's marks.
    u64 StateOf(u32 entry) const;
    void Load();
    void Save() const;

    const Instance& instance;
    Scheduler& scheduler;
    const RtGeometryCache& cache;
    std::unique_ptr<RtBuffer> buffer;
    MarkMap marks;
    ScopedMarks scoped;
    Scope scope{0, -1};
    MarkMap* active = nullptr;
    bool edit_local = false, pending_save = false;
    int edit_entry = -1;
    u64 edit_serial = ~0ull, lighting_revision = 0;
    /// Only index shared and current marks. Most entries skip building either key string.
    mutable std::unordered_set<u64> marked_models, marked_placements;
    mutable bool indexed = false;
    mutable bool odd_keys = false; ///< a key of another form: no shortcut
    void IndexMarks() const;
    /// "placed-light" lines left in the file. Placed lights live in rt_areas.txt and RtAreaLights
    /// takes these over at start-up; any it could not take are written back unchanged.
    std::vector<std::string> kept_lines;
    std::vector<u32> entry_marks;               ///< the buffer's first words
    std::vector<u32> entry_more;                ///< and its second words
    std::vector<u64> entry_states;              ///< StateOf when entry_marks were applied
    /// Per entry when its marks were applied: with PointLight in entry_marks, its mark's
    /// intensity, reach and colour (Applied).
    struct EntryLight {
        float intensity = 0.0f, reach = 0.0f;
        std::array<float, 3> colour{};
    };
    std::vector<EntryLight> entry_lights;
    /// The entries whose TintedWindow mark shines, with its values (RefreshShines).
    std::vector<std::pair<u32, Shine>> entry_shines;
    void RefreshShines();
#ifndef BB_PT_PUBLIC
    struct WindowTimingState {
        u32 serial;
        u64 sample;
        std::array<bool, 9> flags;
    };
    mutable std::unordered_map<u32, WindowTimingState> window_timing;
    mutable u64 window_timing_generation = ~0ull, window_timing_sample = 0;
    mutable u32 window_timing_lines = 0;
#endif
    bool dirty = true;
    bool uploaded = false;
    u64 entry_revision = 0;
    bool show_hidden = false;
    bool has_hidden = false;
    int values_stamp = 0; ///< BbSettings rt_probe_entry_values_stamp
    size_t marked_entries = 0; ///< cache entries when the marks were last applied
    u64 generation = ~0ull;
    u32 logged_applied = 0; ///< the last count logged
};

} // namespace Vulkan
