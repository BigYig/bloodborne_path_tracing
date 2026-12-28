// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: CPU side of the RT geometry cache (docs/RT_SHADOWS.md, "Build order and architecture"):
// draw keys, admission against per-frame and total budgets, index rebasing and the clip->world
// matrix. No Vulkan here; tests/test_rt_cache_policy.cpp covers it.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rt_forward_pane.h"
#include "rt_range_allocator.h" // same directory: the test builds without the engine's include paths

namespace Vulkan::Rt {

// Identity of one static mesh placement. Bloodborne's G-buffer vertex shaders are camera
// relative, and their 416-byte model constants change with the camera, so they are not part of
// the key. The placement comes from the small bone palette (3x4 world matrices, 96+ bytes) that
// static world pieces bind; it does not depend on the camera.
struct DrawKey {
    uint64_t shader{}, geometry{}, indices{}, topology{}, placement{};
    uint32_t index_count{}, instances{}, first_instance{};
    int32_t base_vertex{};
    bool operator==(const DrawKey&) const = default;
};

// A packed batch still uses the game's original instance indices. Group neighbours with the
// same visibility so hiding one placement leaves the other copies and their captures intact.
template <typename Draw>
void ForEachMeshRun(std::span<const uint8_t> hidden, uint32_t first_instance, Draw draw) {
    for (uint32_t i = 0; i < hidden.size();) {
        const uint32_t begin = i++;
        while (i < hidden.size() && hidden[i] == hidden[begin]) {
            ++i;
        }
        draw(first_instance + begin, i - begin, hidden[begin] != 0);
    }
}

struct DrawKeyHash {
    size_t operator()(const DrawKey& k) const {
        uint64_t h = 0;
        const auto mix = [&](uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
        mix(k.shader); mix(k.geometry); mix(k.indices); mix(k.topology); mix(k.placement);
        mix(k.index_count); mix(k.instances); mix(k.first_instance); mix(uint32_t(k.base_vertex));
        return size_t(h);
    }
};

struct Budget {
    uint32_t new_draws_per_frame = 64;       ///< captures started per frame (hitch cap)
    uint32_t new_vertices_per_frame = 1u << 21; ///< capture buffer size, vertices (with refits)
    uint32_t new_triangles_per_frame = 400000;
    // Opaque world positions only pass through a ring (their BLAS keep the triangles), so
    // `vertices` bounds BLAS memory, not a buffer. The index arena is sized so the densest
    // routes (about 16 M triangles live) stay under the eviction trigger. Near it, admissions
    // are refused and eviction reaches the area around the player, which shows as hitching.
    // BLAS cost about 13 B per triangle, so the headroom is cheap.
    uint64_t vertices = 48ull << 20;          ///< world positions (float3) of the entries
    uint64_t indices = 80ull << 20;           ///< arena: u32 indices (~28 M triangles)
    uint32_t entries = 16384;                 ///< bounds buffer slots
};

/// Entry::raster bits (also the TLAS instance's SBT record offset, rt_bounce.comp Raster*).
constexpr uint8_t RasterCullBack = 1, RasterFrontCw = 2;

// One cached mesh placement: world-space vertices and rebased indices in the RT arenas.
struct Entry {
    DrawKey key;
    uint64_t vertex_offset{}, index_offset{}; ///< in elements
    uint32_t vertices{}, indices{};           ///< all instances
    uint64_t created_frame{}, last_seen{};
    bool ready{};                             ///< world positions written (next frame start)
    bool alpha_tested{};                      ///< pixel shader discards: not an opaque caster
    bool dynamic{};                           ///< its mesh turned out animated: not traced
    bool hidden{};                            ///< an alternative drawn more recently replaces it
    bool gone{};                              ///< in view but no longer drawn (CachePolicy::UpdateGone)
    bool superseded{};                        ///< a detailed piece replaced it (UpdateSuperseded)
    /// May be a character holding still (RtGeometryCache::MaybeAnimated): not traced until its
    /// first re-capture matches (EndProbation). A frozen copy traced before that check could
    /// block a live character's own light, such as a torch carrier's.
    bool probation{};
    /// The game's raster state of the draw it was captured from (RasterCullBack, RasterFrontCw).
    /// RT traces every triangle from both sides while the game culls; rays use this to step
    /// through layers the game never shows (rt_bounce.comp HiddenLayer).
    uint8_t raster{};
    uint32_t superseded_by{};                 ///< that piece's entry
    uint64_t seen_since{};                    ///< first frame of the current run of draws
    // RT alpha test (alpha_tested entries whose pixel shader's test is reproduced): per-vertex
    // u, v and factor at alpha_vertex_offset in the alpha vertex arena, and the texture layer.
    bool alpha{};
    uint64_t alpha_vertex_offset{};
    uint32_t alpha_layer{};
    uint64_t next_check{};                    ///< frame of the next re-capture (0: none yet)
    uint32_t checks{};                        ///< re-captures that matched
    bool bounded{};                           ///< bounds read back from the GPU
    std::array<float, 3> min{}, max{};        ///< world AABB (when bounded)
    /// An alpha-tested entry's shape, read back with its bounds (RtGeometryCache::ReadShape).
    /// It tells a leaf cluster (small cards facing every way) from a sheet (a far building's
    /// cut-out, a fence, paper on a floor), which the shared pixel shader cannot.
    struct Shape {
        bool measured{};
        bool sheet{};      ///< not a leaf: most of its area on big triangles
        float area{};      ///< m^2, all triangles
        float typical{};   ///< m^2: the area-weighted mean triangle area
        float big{};       ///< share of the area on triangles of BigTriangle m^2 or more
        float flat{};      ///< largest eigenvalue's share of the normals' area tensor (1: one plane)
        float spread{};    ///< smallest eigenvalue's share (0: no area faces that way)
        float up{};        ///< share of the area facing up or down (n.y^2)
    } shape{};
    // Diagnostics (debug view probe): the draw's largest VS constant buffer other than the
    // 864-byte scene constants, and the camera position of the capture frame.
    uint32_t largest_buffer{};
    uint64_t pixel_shader{};
    bool ForwardPane() const {
        return IsForwardPane(key.shader, pixel_shader, key.index_count);
    }
    std::array<float, 3> capture_camera{};
    /// Placed by the GPU: its palette read as zeros when the draw was recorded, so its key is
    /// the root matrix's address (Rasterizer::RtInstancePlacements) and does not change when
    /// it moves (a door swinging open). Only a re-capture sees the move.
    uint64_t gpu_root{};
    uint64_t gpu_check{}; ///< frame of its next fast re-check (RtGeometryCache::GpuCheckEvery)
    /// Part of one of the game's animated objects (RtMovableObjects: a door, a gate, a lift).
    /// Its world positions are kept (in the alpha arena, like alpha entries') and its own BLAS
    /// is rebuilt from a fresh capture every frame the game draws it near the camera, so it
    /// follows the object at once. Its re-captures only update its box: it is never evicted
    /// for moving, never condemned and never merged.
    bool movable{};
    /// Evicted (CachePolicy::Evict): not traced, and its key may be admitted afresh. The slot
    /// is reused for a later admission once its GPU ranges have cooled (ReturnSlot).
    bool evicted{};
    /// Admissions this slot held before this one. Consumers keeping per-slot state (a BLAS,
    /// glass marks, a pending re-check) compare it to detect a reused slot.
    uint32_t serial{};
    /// Textures at ray hits: the entry's range in the surface vertex arena (count 0: none),
    /// freed on eviction.
    uint64_t surface_offset{};
    uint32_t surface_count{};
};

/// Volume of the intersection over the volume of the union, boxes padded by `pad` per side
/// (flat pieces have no volume of their own).
inline double BoxIou(const Entry& a, const Entry& b, double pad = 0.01) {
    double inter = 1.0, va = 1.0, vb = 1.0;
    for (int i = 0; i < 3; ++i) {
        const double a0 = a.min[i] - pad, a1 = a.max[i] + pad;
        const double b0 = b.min[i] - pad, b1 = b.max[i] + pad;
        inter *= std::max(0.0, std::min(a1, b1) - std::max(a0, b0));
        va *= a1 - a0;
        vb *= b1 - b0;
    }
    return inter / (va + vb - inter);
}

/// The share of `inner`'s volume inside `outer`'s box padded by `pad` per side.
inline double BoxInside(const Entry& inner, const Entry& outer, double pad = 0.5) {
    double inter = 1.0, volume = 1.0;
    for (int i = 0; i < 3; ++i) {
        const double i0 = inner.min[i] - 0.01, i1 = inner.max[i] + 0.01;
        inter *= std::max(0.0, std::min(i1, outer.max[i] + pad) - std::max(i0, outer.min[i] - pad));
        volume *= i1 - i0;
    }
    return inter / volume;
}

/// Triangles per square metre of the box's ground footprint (x, z; each side at least 1 m).
inline double FootprintDensity(const Entry& e) {
    const double x = std::max(1.0, double(e.max[0] - e.min[0]));
    const double z = std::max(1.0, double(e.max[2] - e.min[2]));
    return double(e.indices / 3) / (x * z);
}

/// Distance from `p` to the entry's box (0 inside).
inline float BoxDistance(const Entry& e, const std::array<float, 3>& p) {
    float d2 = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const float d = std::max({e.min[i] - p[i], 0.0f, p[i] - e.max[i]});
        d2 += d * d;
    }
    return std::sqrt(d2);
}

/// Whether the whole box is on screen (`margin` of the half-extent kept free) and within
/// `max_distance` of the camera, by a G-buffer draw's camera: clip = R * (world - camera, 1),
/// R = `rows` (row-major 4x4, floats 200-215 of the scene constants). False for an orthographic
/// R (no w row).
inline bool BoxInView(const Entry& e, const std::array<float, 3>& camera,
                      const std::array<float, 16>& rows, float max_distance,
                      float margin = 0.95f) {
    if (std::abs(rows[12]) + std::abs(rows[13]) + std::abs(rows[14]) < 1e-9f ||
        BoxDistance(e, camera) > max_distance) {
        return false;
    }
    for (int corner = 0; corner < 8; ++corner) {
        float rel[3];
        for (int i = 0; i < 3; ++i) {
            rel[i] = ((corner >> i) & 1 ? e.max[i] : e.min[i]) - camera[i];
        }
        float clip[4];
        for (int r = 0; r < 4; ++r) {
            clip[r] = rows[r * 4 + 0] * rel[0] + rows[r * 4 + 1] * rel[1] +
                      rows[r * 4 + 2] * rel[2] + rows[r * 4 + 3];
        }
        if (clip[3] < 0.1f || std::abs(clip[0]) > margin * clip[3] ||
            std::abs(clip[1]) > margin * clip[3]) {
            return false;
        }
    }
    return true;
}

class CachePolicy {
public:
    enum class Result { Known, Admitted, FrameCap, Full, Invalid };
    struct Stats {
        uint64_t draws{}, known{}, admitted{}, frame_cap{}, full{}, invalid{}, unstable{},
            evicted{}, reused{};
    };

    explicit CachePolicy(Budget budget = {}) : budget{budget}, index_space{budget.indices} {}

    /// Notes a draw; true when its key is already cached (nothing to capture).
    bool Touch(const DrawKey& key, uint64_t frame) { return Find(key, frame).has_value(); }

    /// The cached entry of a key, if any (no statistics, no touch). A twin's key gives the
    /// entry it is drawn as.
    std::optional<uint32_t> Peek(const DrawKey& key) const {
        if (const auto it = lookup.find(key); it != lookup.end()) {
            return it->second;
        }
        const auto it = aliases.find(key);
        return it == aliases.end() ? std::nullopt : std::optional<uint32_t>{it->second};
    }

    /// Like Touch, returning the cached entry's index. `twin`: the key is a twin's (the entry
    /// was captured from another key's draws).
    std::optional<uint32_t> Find(const DrawKey& key, uint64_t frame, bool* twin = nullptr) {
        ++stats.draws;
        const auto found = Peek(key);
        if (!found) {
            return std::nullopt;
        }
        if (twin) {
            *twin = !lookup.contains(key);
        }
        Seen(*found, frame);
        ++stats.known;
        return found;
    }
    /// The game drew entry `index` this frame (Find, or a draw left out: see-through glass).
    void Seen(uint32_t index, uint64_t frame) {
        auto& e = entries[index];
        if (e.last_seen + 1 < frame) {
            e.seen_since = frame;
        }
        e.last_seen = frame;
        // Gone and drawn again: back in the TLAS from this frame's second build, not the
        // next frame's first (UpdateGone runs at frame start). Otherwise a mesh the game draws
        // by turns as a cached piece and as part of a live-traced batch would have neither
        // copy traced on the frame it switches back.
        if (e.gone) {
            e.gone = false;
            ++dynamic_version;
            drawn_again.push_back(index);
        }
    }
    /// Entries whose `gone` Seen cleared since the last call (for the caller's log).
    std::vector<uint32_t> TakeDrawnAgain() { return std::exchange(drawn_again, {}); }

    /// After Touch returned false: whether the key was drawn in each of the last `frames`
    /// frames. Animated geometry with a small bone palette (weapons, gear, props) gets a new key
    /// every frame it moves and never qualifies; static placements do after `frames` frames.
    bool Stable(const DrawKey& key, uint64_t frame, uint32_t frames) {
        auto& streak = streaks[key];
        if (streak.last + 1 < frame || streak.last == 0) {
            streak.first = frame; // new, or not drawn last frame
        }
        streak.last = frame;
        if (frame - streak.first + 1 >= frames) {
            return true;
        }
        ++stats.unstable;
        return false;
    }
    /// Stable for per-instance placements: true once the key was seen on an earlier frame
    /// within `window` frames. A placement is the hash of one static world matrix, which
    /// repeats; an animated mesh's palette hash changes every frame and never repeats. The
    /// consecutive-frames test above starves instances that the game moves in and out of a
    /// packed batch as the view changes.
    bool SeenAgain(const DrawKey& key, uint64_t frame, uint64_t window) {
        auto& streak = streaks[key];
        const bool again =
            streak.last != 0 && streak.last != frame && frame - streak.last <= window;
        if (streak.last + 1 < frame || streak.last == 0) {
            streak.first = frame;
        }
        streak.last = frame;
        if (again) {
            return true;
        }
        ++stats.unstable;
        return false;
    }
    // Animated meshes (characters) can hold still long enough to pass Stable, e.g. in the pose
    // of a loading screen. A mesh (key without placement) whose draws are unstable in more than
    // DynamicFrames of the last DynamicWindow frames is animated: its entries are marked dynamic
    // (consumers skip them) and it is never captured again in this area. Static meshes are only
    // unstable for the first Stable frames of each placement.
    // A mesh drawn from other vertex buffers is the same mesh when its vertex shader, index
    // buffer and count match (a character's parts may be drawn from one set of buffers while it
    // stands still, then from another): once one of them animates, all do (dynamic_bodies).
    static constexpr uint32_t DynamicWindow = 120, DynamicFrames = 40;
    bool IsDynamic(const DrawKey& key) const {
        const auto it = meshes.find(Mesh(key));
        return (it != meshes.end() && it->second.dynamic) || dynamic_bodies.contains(Body(key));
    }
    /// True: this call condemned the mesh (the caller logs what it was).
    bool NoteUnstable(const DrawKey& key, uint64_t frame) {
        auto& mesh = meshes[Mesh(key)];
        if (mesh.dynamic || mesh.last_frame == frame) {
            return false;
        }
        if (mesh.frames == 0 || frame - mesh.window_start >= DynamicWindow) {
            mesh.window_start = frame;
            mesh.frames = 0;
        }
        mesh.last_frame = frame;
        if (++mesh.frames <= DynamicFrames) {
            return false;
        }
        MarkDynamic(key);
        return true;
    }
    /// The mesh of `key` is animated: its entries stop being traced, it is never captured again.
    void MarkDynamic(const DrawKey& key) {
        auto& mesh = meshes[Mesh(key)];
        if (mesh.dynamic) {
            return;
        }
        mesh.dynamic = true;
        ++dynamic_meshes;
        const DrawKey identity = Mesh(key), body = Body(key);
        dynamic_bodies.insert(body);
        for (auto& entry : entries) {
            if (!entry.dynamic && (Mesh(entry.key) == identity || Body(entry.key) == body)) {
                entry.dynamic = true;
                ++dynamic_version;
            }
        }
    }
    // A re-capture that moved gets the mesh evicted and captured afresh before it is condemned
    // as animated. A map piece that really moves changes the matrices its placement key hashes,
    // so its key changes with it and never matches a cached entry. A move under the same key
    // means the key matched another copy of the mesh or reloaded/stale content (key collisions,
    // docs/RT_SHADOWS.md); marking the mesh dynamic would drop every copy from the TLAS
    // whenever the game culls it. Map pieces are forgiven MapMoveLimit times. Everything else
    // is forgiven once: a single bad capture can show a move of a few centimetres, while a
    // character that holds still keeps breathing and moves again at the retry's own re-check,
    // taking the second strike. The retried entry is back on probation (not traced until a
    // matching re-capture), so no frozen copy shades inside a live character meanwhile.
    static constexpr uint32_t MapMoveLimit = 4, MoveLimit = 1;
    /// True: evict the moved entry and let it be recaptured. False: the limit is spent.
    bool ForgiveMoved(const DrawKey& key, bool map_piece) {
        auto& mesh = meshes[Mesh(key)];
        if (mesh.dynamic || mesh.move_evictions >= (map_piece ? MapMoveLimit : MoveLimit)) {
            return false;
        }
        ++mesh.move_evictions;
        return true;
    }
    // A single same-key move never condemns a mesh: a real mover's matrices change its
    // placement hash, so its key changes with it and the old entry just stops being drawn.
    // A "move" under an unchanged key is a bad capture, reloaded content or a key collision.
    // Condemning those would leave the mesh traced only on frames the game draws it, so its
    // shadow would come and go with the camera. Past ForgiveMoved's limit, re-captures go on,
    // slowed to one per MoveCooldown frames per mesh so copies colliding on one key cannot
    // thrash the capture budget.
    static constexpr uint64_t MoveCooldown = 120;
    /// True: evict the moved entry for a slow recapture. False: keep tracing it as it is.
    bool AllowMovedRecapture(const DrawKey& key, uint64_t frame) {
        auto& mesh = meshes[Mesh(key)];
        if (mesh.dynamic || frame - mesh.last_move_eviction < MoveCooldown) {
            return false;
        }
        mesh.last_move_eviction = frame;
        return true;
    }
    // Repeated moves do condemn. A standing character breathes, so its entry "moves" at every
    // re-check; without this its shadow would stay a statue, re-captured each cooldown. What
    // separates it from one bad capture or a map key collision is repetition without a clean
    // re-check between: a bad capture's fresh copy matches its next re-check and the count
    // resets. Map pieces keep their own forgiveness and are exempt.
    static constexpr uint32_t MovedCondemnLimit = 3;
    /// A re-check found the mesh moved again. True: MovedCondemnLimit re-checks in a row found
    /// it elsewhere, so it is animated and now condemned.
    bool NoteMoved(const DrawKey& key, bool map_piece) {
        auto& mesh = meshes[Mesh(key)];
        if (mesh.dynamic) {
            return false;
        }
        ++mesh.consecutive_moves;
        if (map_piece || mesh.consecutive_moves < MovedCondemnLimit) {
            return false;
        }
        MarkDynamic(key);
        return true;
    }
    /// A re-check matched: whatever moved before was a bad capture, not animation.
    void NoteRecheckMatched(const DrawKey& key) {
        const auto it = meshes.find(Mesh(key));
        if (it != meshes.end()) {
            it->second.consecutive_moves = 0;
        }
    }

    /// The entry's first re-capture matched: it is static and traced from now on.
    void EndProbation(uint32_t index) {
        if (entries[index].probation) {
            entries[index].probation = false;
            ++dynamic_version;
        }
    }
    /// Changes whenever entries become dynamic (consumers rebuild what they trace).
    uint64_t DynamicVersion() const { return dynamic_version; }
    uint32_t DynamicMeshes() const { return dynamic_meshes; }

    /// Forgets streaks not continued for a while (call now and then).
    void TrimStreaks(uint64_t frame) {
        std::erase_if(streaks, [frame](const auto& s) { return s.second.last + 2 < frame; });
    }

    /// After Touch returned false: admits a new entry when the budgets allow. `vertices` is per
    /// instance, `indices` the rebased count for all instances. On Admitted, `entry` is the new
    /// entry.
    Result Consider(const DrawKey& key, uint32_t vertices, uint32_t indices, uint64_t frame,
                    uint32_t& entry) {
        if (lookup.contains(key) || aliases.contains(key)) {
            return Result::Known;
        }
        const uint64_t total_vertices = uint64_t(vertices) * key.instances;
        if (!vertices || !key.instances || indices < 3 || total_vertices > UINT32_MAX) {
            ++stats.invalid;
            return Result::Invalid;
        }
        if (frame_draws >= budget.new_draws_per_frame ||
            frame_vertices + total_vertices > budget.new_vertices_per_frame ||
            frame_triangles + indices / 3 > budget.new_triangles_per_frame) {
            ++stats.frame_cap;
            return Result::FrameCap;
        }
        if (used_vertices + total_vertices > budget.vertices ||
            (entries.size() >= budget.entries && free_slots.empty())) {
            ++stats.full;
            return Result::Full;
        }
        const auto index_offset = index_space.Allocate(indices);
        if (!index_offset) {
            ++stats.full;
            return Result::Full;
        }
        Entry fresh{key, used_vertices, *index_offset, uint32_t(total_vertices), indices,
                    frame, frame, false};
        if (entries.size() < budget.entries) {
            entry = uint32_t(entries.size());
            entries.push_back(fresh);
        } else {
            // The slot of an evicted entry, cooled and given back (ReturnSlot): its serial
            // changes so consumers of the slot start over.
            entry = free_slots.back();
            free_slots.pop_back();
            fresh.serial = entries[entry].serial + 1;
            entries[entry] = fresh;
            ++stats.reused;
        }
        entries[entry].seen_since = frame;
        lookup.emplace(key, entry);
        streaks.erase(key);
        used_vertices += total_vertices;
        ++frame_draws;
        frame_vertices += uint32_t(total_vertices);
        frame_triangles += indices / 3;
        ++stats.admitted;
        return Result::Admitted;
    }

    void NextFrame() {
        frame_draws = frame_vertices = frame_triangles = 0;
    }
    // Alternatives (docs/RT_SHADOWS.md, "The walk back: LOD swaps, reloads"): the game replaces
    // some meshes by others with the same bounds, never drawing both in one frame: map-piece LOD
    // and reloads at other addresses (new keys). Both stay cached, overlapping. Two entries are
    // alternatives when their boxes match (IoU >= AlternativeIou) and they were created
    // AlternativeGap frames apart or more, until both are drawn in one frame (then they are
    // parts of one scene, e.g. a decal on a wall). Of each pair only the one drawn last is
    // traced.
    static constexpr double AlternativeIou = 0.9;
    static constexpr uint64_t AlternativeGap = 60;
    /// Entry `index` got its bounds: pairs it with the bounded entries it may replace.
    void NoteBounded(uint32_t index) {
        const auto& b = entries[index];
        // A transparent pane can cover an entire wall without replacing it.
        if (b.ForwardPane()) {
            return;
        }
        for (uint32_t i = 0; i < entries.size(); ++i) {
            const auto& a = entries[i];
            if (i == index || !a.bounded || a.ForwardPane()) {
                continue;
            }
            const uint64_t gap = a.created_frame > b.created_frame ? a.created_frame - b.created_frame
                                                                   : b.created_frame - a.created_frame;
            if (gap >= AlternativeGap && BoxIou(a, b) >= AlternativeIou) {
                alternatives.push_back({i, index});
            }
        }
    }
    /// Once a frame, after the previous frame's draws: pairs drawn together stop being
    /// alternatives; an entry with an alternative drawn later is hidden. Returns the entries
    /// whose `hidden` changed (consumers rebuild the TLAS: DynamicVersion changes).
    std::vector<uint32_t> UpdateAlternatives() {
        std::vector<uint32_t> changed;
        if (alternatives.empty()) {
            return changed;
        }
        std::erase_if(alternatives, [&](const Alternative& pair) {
            return entries[pair.a].last_seen == entries[pair.b].last_seen;
        });
        std::vector<bool> hide(entries.size());
        for (const auto& pair : alternatives) {
            const auto& a = entries[pair.a];
            const auto& b = entries[pair.b];
            if (a.dynamic || b.dynamic) {
                continue;
            }
            hide[a.last_seen < b.last_seen ? pair.a : pair.b] = true;
        }
        for (uint32_t i = 0; i < entries.size(); ++i) {
            if (entries[i].hidden != hide[i]) {
                entries[i].hidden = hide[i];
                changed.push_back(i);
            }
        }
        if (!changed.empty()) {
            ++dynamic_version;
        }
        return changed;
    }
    size_t Alternatives() const { return alternatives.size(); }

    // Gone: breakable props are static meshes drawn with a character pixel shader. Once broken
    // the game stops drawing them, but their entry would still be traced, leaving the prop's
    // shadow behind. An entry `in_view` says is fully on screen and near, not drawn for GoneAge
    // frames, is gone: not traced until it is drawn again. Limited to the entries `in_view`
    // accepts (the props), since a map piece in view may just be occluded.
    static constexpr uint64_t GoneAge = 30;
    /// Once a frame, after the frame's draws (last_seen of this frame's draws == frame). Returns
    /// the entries whose `gone` changed (DynamicVersion changes).
    template <class InView>
    std::vector<uint32_t> UpdateGone(uint64_t frame, InView&& in_view) {
        std::vector<uint32_t> changed;
        for (uint32_t i = 0; i < entries.size(); ++i) {
            auto& e = entries[i];
            const uint64_t age = frame - e.last_seen;
            bool gone = e.gone;
            if (e.gone) {
                gone = age > 0;
            } else if (age >= GoneAge && e.ready && e.bounded && !e.evicted && !e.dynamic) {
                gone = in_view(e);
            }
            if (gone != e.gone) {
                e.gone = gone;
                changed.push_back(i);
            }
        }
        if (!changed.empty()) {
            ++dynamic_version;
        }
        return changed;
    }

    // Superseded: a district's far LOD (one coarse map piece) can stay cached after the game
    // swaps in the detailed pieces near the player. A coarse surface lying just above theirs
    // acts as a lid that shadows every ray. Alternatives miss it (one coarse box over many small
    // ones). A static entry not drawn for SupersededAge frames is superseded when a denser piece
    // (by SupersededDensity, at least SupersededMinTriangles) inside its box has been drawn
    // without a break since, for SupersededAge frames too. That piece is on screen, so the outer
    // box is too: the game is not culling the coarse one as off screen or occluded (those stay
    // traced for their shadows), it replaced it. The unbroken run matters: a prop coming into
    // view inside a building must not supersede the building, which the game may draw again a
    // few frames later. Traced again once drawn again, or once the piece that replaced it is
    // evicted.
    static constexpr uint64_t SupersededAge = 60;
    // Stale: far LOD pieces captured from a distance can stay traced beside the player when the
    // detailed pieces inside their boxes are drawn, but never for SupersededAge frames without
    // a break (the game culls small pieces as the view turns). Every ray then crosses the coarse
    // pieces, which can double the trace cost. A coarse piece not drawn for SupersededStaleAge
    // frames is not about to be drawn (far LOD shows from far away), so a denser piece inside
    // its box drawn now supersedes it without the unbroken run. Drawn again, it is traced again.
    static constexpr uint64_t SupersededStaleAge = 600;
    static constexpr double SupersededInside = 0.9, SupersededDensity = 4.0;
    static constexpr uint32_t SupersededMinTriangles = 64;
    static constexpr uint32_t SupersededSlices = 16; ///< each frame searches 1/16 of the entries
    /// Once a frame, after the frame's draws (last_seen of this frame's draws == frame). Returns
    /// the entries whose `superseded` changed (DynamicVersion changes).
    std::vector<uint32_t> UpdateSuperseded(uint64_t frame) {
        std::vector<uint32_t> changed;
        const auto live = [](const Entry& e) {
            return e.ready && e.bounded && !e.evicted && !e.dynamic && !e.ForwardPane();
        };
        for (uint32_t i = 0; i < entries.size(); ++i) {
            auto& e = entries[i];
            if (e.superseded &&
                (e.last_seen == frame || e.evicted || !live(entries[e.superseded_by]))) {
                e.superseded = false;
                changed.push_back(i);
            }
        }
        // The drawn pieces' few fields side by side: the search below visits each of them for
        // every candidate.
        struct Drawn {
            uint64_t seen_since;
            double density;
            float min[3], max[3];
            uint32_t index;
        };
        std::vector<Drawn> drawn;
        for (uint32_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            if (live(e) && e.last_seen + 1 >= frame && e.indices / 3 >= SupersededMinTriangles) {
                drawn.push_back({e.seen_since, FootprintDensity(e),
                                 {e.min[0], e.min[1], e.min[2]},
                                 {e.max[0], e.max[1], e.max[2]}, i});
            }
        }
        for (uint32_t i = uint32_t(frame % SupersededSlices); i < entries.size();
             i += SupersededSlices) {
            auto& a = entries[i];
            if (a.superseded || !live(a) || frame < a.last_seen + SupersededAge) {
                continue;
            }
            const double density = FootprintDensity(a) * SupersededDensity;
            const bool stale = frame >= a.last_seen + SupersededStaleAge;
            for (const Drawn& b : drawn) {
                // Apart on any axis (BoxInside's padding included): none of it is inside.
                if (b.seen_since <= a.last_seen || b.density < density ||
                    b.min[0] > a.max[0] + 0.51f || b.max[0] < a.min[0] - 0.51f ||
                    b.min[1] > a.max[1] + 0.51f || b.max[1] < a.min[1] - 0.51f ||
                    b.min[2] > a.max[2] + 0.51f || b.max[2] < a.min[2] - 0.51f) {
                    continue;
                }
                if ((stale || frame >= b.seen_since + SupersededAge) &&
                    BoxInside(entries[b.index], a) >= SupersededInside) {
                    a.superseded = true;
                    a.superseded_by = b.index;
                    changed.push_back(i);
                    break;
                }
            }
        }
        if (!changed.empty()) {
            ++dynamic_version;
        }
        return changed;
    }

    // Not in the picture: a far LOD can wrap the real mesh closely (posts a few centimetres
    // around the real ones) and shadow it. Its box lies inside the detailed piece's (the reverse
    // of the case above), so the box rules miss it. The screen does not: the camera's rays meet
    // it in front of the surface the game drew there (rt_foliage.comp PhantomVotes), which no
    // mesh of the game's scene can be. Such an entry not drawn for SupersededAge frames, nor
    // during the votes, is superseded by itself: traced again once drawn again
    // (UpdateSuperseded's first loop).
    /// Returns whether entry `index` (met in front since frame `since`) was taken out now.
    bool NotInPicture(uint32_t index, uint64_t frame, uint64_t since) {
        auto& e = entries[index];
        if (e.superseded || !e.ready || !e.bounded || e.evicted || e.dynamic ||
            e.created_frame >= since || e.last_seen >= since ||
            frame < e.last_seen + SupersededAge) {
            return false; // a reused slot's or a drawn entry's votes are not its own verdict
        }
        e.superseded = true;
        e.superseded_by = index;
        ++dynamic_version;
        return true;
    }

    // Twins: one map piece drawn by two vertex shaders (in an instanced batch or on its own, as
    // the view changes) is two keys for the same triangles: same geometry, indices and count,
    // the same box. As alternatives they would take turns being traced every few frames. The
    // later one becomes the earlier one's twin instead: evicted once its bounds are known, its
    // key then finds the earlier entry (Peek, Find), whose draws it keeps counting.
    static constexpr double TwinIou = 0.98;
    /// Entry `index` got its bounds: the live entry of the same mesh at the same place, if any
    /// (call before NoteBounded; then Evict `index` and call Twin).
    std::optional<uint32_t> TwinOf(uint32_t index) {
        const auto& b = entries[index];
        auto& same = meshes_at[Twin(b.key)];
        std::optional<uint32_t> found;
        std::erase_if(same, [&](uint32_t i) { return entries[i].evicted; });
        for (const uint32_t i : same) {
            const auto& a = entries[i];
            if (!found && i != index && a.bounded && !a.dynamic && !b.dynamic &&
                a.alpha_tested == b.alpha_tested && a.ForwardPane() == b.ForwardPane() &&
                BoxIou(a, b) >= TwinIou) {
                found = i;
            }
        }
        if (!found) {
            same.push_back(index);
        }
        return found;
    }
    /// `key` (its own entry evicted) is drawn as entry `of` from now on, until `of` is evicted.
    void Twin(const DrawKey& key, uint32_t of) {
        aliases[key] = of;
        ++twins;
    }
    uint64_t Twins() const { return twins; }
    size_t TwinKeys() const { return aliases.size(); }

    /// Entry `index` leaves the cache (not drawn for a while, docs/RT_SHADOWS.md "Eviction"):
    /// its key can be admitted afresh, its alternative pairs are forgotten and the vertex
    /// counter is released. The caller owns the arena ranges: it frees the index range
    /// (FreeIndices) and its own arenas' space once no frame in flight can still read them,
    /// and then gives the slot back for reuse (ReturnSlot).
    void Evict(uint32_t index) {
        auto& entry = entries[index];
        if (entry.evicted) {
            return;
        }
        entry.evicted = true;
        entry.next_check = 0;
        lookup.erase(entry.key);
        // The twin bucket cleans up lazily on `evicted` (TwinOf) - too late for a reused
        // slot, whose new entry would compare boxes as the old mesh.
        if (const auto at = meshes_at.find(Twin(entry.key)); at != meshes_at.end()) {
            std::erase(at->second, index);
        }
        std::erase_if(aliases, [index](const auto& alias) { return alias.second == index; });
        std::erase_if(alternatives, [index](const Alternative& pair) {
            return pair.a == index || pair.b == index;
        });
        used_vertices -= std::min<uint64_t>(used_vertices, entry.vertices);
        ++stats.evicted;
        ++dynamic_version; // consumers drop it from the TLAS
    }
    /// Eviction candidates, farthest from `camera` first: bounded entries not drawn for `age`
    /// frames (`dynamic_age` for dynamic ones) and at least `min_age` old. The game only draws
    /// what the camera sees, so "not drawn" also means "behind the player": entries whose box
    /// is within `keep_radius` m are at the end of the list (`nearby` of them), for the caller to
    /// take only when the arenas are close to full. The buildings around the player cast the
    /// shadows and bounce light of what is on screen, so turning away must not drop them.
    struct EvictionOrder {
        std::vector<uint32_t> entries;
        uint32_t nearby{}; ///< (not `near`: a Windows header macro)
    };
    EvictionOrder EvictionCandidates(const std::array<float, 3>& camera, uint64_t frame,
                                     uint64_t age, uint64_t dynamic_age, uint64_t min_age,
                                     float keep_radius) const {
        std::vector<std::pair<float, uint32_t>> found;
        for (uint32_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            const uint64_t limit = e.dynamic ? dynamic_age : age;
            if (e.evicted || !e.ready || !e.bounded || frame < e.last_seen + limit ||
                frame < e.created_frame + min_age) {
                continue;
            }
            // Hidden (an LOD alternative), superseded and gone entries are not traced, so they
            // free their arenas before any visible nearby mesh does, whatever their distance.
            const bool idle = e.hidden || e.superseded || e.gone;
            const float distance = BoxDistance(e, camera);
            found.emplace_back(idle ? std::max(distance, keep_radius) : distance, i);
        }
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
            return a.first != b.first ? a.first > b.first : a.second < b.second;
        });
        EvictionOrder order;
        order.entries.reserve(found.size());
        for (const auto& [distance, i] : found) {
            order.entries.push_back(i);
            order.nearby += distance < keep_radius ? 1 : 0;
        }
        return order;
    }
    /// An evicted entry's index range, once the GPU is done with it.
    void FreeIndices(uint64_t offset, uint32_t count) { index_space.Free(offset, count); }

    /// An evicted entry's slot once the GPU and every consumer are done with it: the next
    /// admission past the entry budget reuses it (Consider; the serial changes).
    void ReturnSlot(uint32_t index) {
        if (entries[index].evicted) {
            free_slots.push_back(index);
        }
    }
    /// Slots holding a live or still-cooling entry (at most budget.entries).
    uint32_t UsedSlots() const { return uint32_t(entries.size() - free_slots.size()); }

    /// Consecutive moved re-checks of the mesh so far (NoteMoved), for the condemnation log.
    uint32_t ConsecutiveMoves(const DrawKey& key) const {
        const auto it = meshes.find(Mesh(key));
        return it != meshes.end() ? it->second.consecutive_moves : 0;
    }

    /// Area change: every entry goes (the caller makes sure the GPU no longer reads them).
    void Clear() {
        entries.clear();
        free_slots.clear();
        alternatives.clear();
        lookup.clear();
        aliases.clear();
        meshes_at.clear();
        streaks.clear();
        meshes.clear();
        dynamic_bodies.clear();
        dynamic_meshes = 0;
        ++dynamic_version;
        used_vertices = 0;
        index_space.Clear();
        NextFrame();
    }

    // LOD diagnostic (docs/RT_SHADOWS.md, "Main risk: LOD switching"): two entries with almost
    // the same world bounds (IoU >= min_iou) created at least `min_gap` frames apart are probably
    // two detail levels of one object, now overlapping. Submeshes of one object are created in
    // the same frame; LOD meshes appear when the distance changes. FLVER LODs may share their
    // vertex buffer and differ only in the index list, so the geometry hash is not compared.
    struct LodReport {
        uint32_t bounded{}, pairs{};
        uint64_t later_triangles{}; ///< triangles of the later entry of each pair (once per entry)
        std::vector<std::pair<uint32_t, uint32_t>> examples; ///< up to 6 pairs (entry indices)
    };
    LodReport Lod(double min_iou, uint64_t min_gap) const {
        LodReport report;
        std::vector<bool> counted(entries.size());
        for (uint32_t i = 0; i < entries.size(); ++i) {
            const auto& a = entries[i];
            if (!a.bounded) continue;
            ++report.bounded;
            for (uint32_t j = i + 1; j < entries.size(); ++j) {
                const auto& b = entries[j];
                if (!b.bounded || b.created_frame < a.created_frame + min_gap) continue;
                if (BoxIou(a, b) < min_iou) continue;
                ++report.pairs;
                if (!counted[j]) {
                    counted[j] = true;
                    report.later_triangles += b.indices / 3;
                }
                if (report.examples.size() < 6) report.examples.emplace_back(i, j);
            }
        }
        return report;
    }

    std::span<Entry> Entries() { return entries; }
    std::span<const Entry> Entries() const { return entries; }
    uint64_t UsedVertices() const { return used_vertices; }
    uint64_t UsedIndices() const { return index_space.Used(); }
    const Budget& Limits() const { return budget; }
    Stats stats;

private:
    Budget budget;
    std::vector<Entry> entries;
    std::vector<uint32_t> free_slots; ///< evicted, cooled, reusable (ReturnSlot/Consider)
    std::unordered_map<DrawKey, uint32_t, DrawKeyHash> lookup;
    struct Streak {
        uint64_t first{}, last{};
    };
    std::unordered_map<DrawKey, Streak, DrawKeyHash> streaks;
    static DrawKey Mesh(DrawKey key) {
        key.placement = 0;
        return key;
    }
    /// The mesh whatever its vertex buffers: vertex shader, index buffer and count.
    /// Also whatever its instance count: an instanced crowd's draws (2 or 3 messengers) are
    /// one body (PrepareDraw notes them with one instance).
    static DrawKey Body(DrawKey key) {
        key.placement = 0;
        key.geometry = 0;
        key.base_vertex = 0;
        key.instances = 0;
        key.first_instance = 0;
        return key;
    }
    std::unordered_set<DrawKey, DrawKeyHash> dynamic_bodies;
    /// Twins: the mesh whatever its shader and placement (geometry, indices, count, base vertex).
    static DrawKey Twin(DrawKey key) {
        key.shader = 0;
        key.placement = 0;
        key.first_instance = 0;
        return key;
    }
    std::unordered_map<DrawKey, uint32_t, DrawKeyHash> aliases; ///< twin key -> entry
    std::unordered_map<DrawKey, std::vector<uint32_t>, DrawKeyHash> meshes_at; ///< by Twin
    uint64_t twins = 0;
    struct Alternative {
        uint32_t a, b; ///< entry indices
    };
    std::vector<Alternative> alternatives;
    struct MeshState {
        uint64_t window_start{}, last_frame{};
        uint64_t last_move_eviction{}; ///< AllowMovedRecapture
        uint32_t frames{};
        uint32_t move_evictions{};     ///< ForgiveMoved
        uint32_t consecutive_moves{};  ///< NoteMoved, reset by NoteRecheckMatched
        bool dynamic{};
    };
    std::unordered_map<DrawKey, MeshState, DrawKeyHash> meshes;
    uint64_t dynamic_version = 0;
    std::vector<uint32_t> drawn_again; ///< Seen cleared their `gone` (TakeDrawnAgain)
    uint32_t dynamic_meshes = 0;
    uint64_t used_vertices = 0;
    RangeAllocator index_space; ///< the index arena (evicted ranges reused)
    uint32_t frame_draws = 0, frame_vertices = 0, frame_triangles = 0;
};

// Guest triangle-list indices -> u32 indices into the captured vertices of the draw, for all
// instances (instance i's vertices follow at i * vertices). `lowest` is the smallest index the
// draw uses (the capture's slot 0). A primitive restart drops the incomplete triangle.
// Returns the number written; `out` needs room for indices.size() * instances.
template <class Index>
uint32_t RebaseIndices(std::span<const Index> indices, uint32_t lowest, uint32_t vertices,
                       uint32_t instances, bool restart, uint32_t* out) {
    // The usual case, every index in range and no restart: straight loops without a branch per
    // index. Anything else is redone by the careful loop below.
    const size_t whole = indices.size() / 3 * 3;
    uint32_t odd = 0;
    for (size_t i = 0; i < whole; ++i) {
        const uint32_t local = uint32_t(indices[i]) - lowest;
        odd |= uint32_t(local >= vertices) |
               uint32_t(restart && indices[i] == std::numeric_limits<Index>::max());
        out[i] = local;
    }
    if (!odd) {
        for (uint32_t instance = 1; instance < instances; ++instance) {
            const uint32_t offset = instance * vertices;
            uint32_t* copy = out + size_t(instance) * whole;
            for (size_t i = 0; i < whole; ++i) {
                copy[i] = uint32_t(indices[i]) - lowest + offset; // `out` may be upload memory
            }
        }
        return uint32_t(whole * instances);
    }
    uint32_t written = 0;
    for (uint32_t instance = 0; instance < instances; ++instance) {
        const uint32_t offset = instance * vertices;
        uint32_t pending[3];
        uint32_t count = 0;
        bool bad = false;
        for (const auto index : indices) {
            if (restart && index == std::numeric_limits<Index>::max()) {
                count = 0;
                bad = false;
                continue;
            }
            const uint32_t local = uint32_t(index) - lowest;
            // Outside the scanned range: drop this triangle, keep the list aligned.
            bad |= uint32_t(index) < lowest || local >= vertices;
            pending[count++] = local + offset;
            if (count == 3) {
                if (!bad) {
                    out[written++] = pending[0];
                    out[written++] = pending[1];
                    out[written++] = pending[2];
                }
                count = 0;
                bad = false;
            }
        }
    }
    return written;
}

using Mat4 = std::array<double, 16>; ///< row-major

inline bool Invert(const Mat4& m, Mat4& out) {
    // Gauss-Jordan with partial pivoting.
    double a[4][8];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            a[r][c] = m[r * 4 + c];
            a[r][c + 4] = r == c ? 1.0 : 0.0;
        }
    }
    for (int c = 0; c < 4; ++c) {
        int pivot = c;
        for (int r = c + 1; r < 4; ++r) {
            if (std::abs(a[r][c]) > std::abs(a[pivot][c])) pivot = r;
        }
        if (std::abs(a[pivot][c]) < 1e-30) return false;
        if (pivot != c) {
            for (int k = 0; k < 8; ++k) std::swap(a[c][k], a[pivot][k]);
        }
        const double inv = 1.0 / a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] *= inv;
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double f = a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) out[r * 4 + c] = a[r][c + 4];
    }
    return true;
}

// Clip -> world for a G-buffer draw, from its 864-byte scene constants. The vertex shader
// (e.g. 9da6aacb) computes clip = R * (world - camera, 1) with R = floats 200-215 (rows) and
// camera = floats 183, 187, 191 (the translation of the inverse view at 180-191).
// A full R^-1 would recover depth from clip.z, which a perspective projection with a 0.05 near
// plane leaves with ~1 m of float error at 900 m. Clip x, y and w are linear in the position,
// so those three rows are solved instead (x, y and z for an orthographic R, whose w row is
// constant). Then world = m * (clip.x, clip.y, clip.w or clip.z, 1), m affine.
struct ClipToWorldTransform {
    Mat4 m{};          ///< row-major; last row (0, 0, 0, 1)
    bool use_w = true; ///< third input is clip.w (perspective) or clip.z (orthographic)
};

inline bool ClipToWorld(std::span<const float, 216> c, ClipToWorldTransform& out) {
    const auto at = [&](int row, int col) { return double(c[200 + row * 4 + col]); };
    out.use_w = std::abs(at(3, 0)) + std::abs(at(3, 1)) + std::abs(at(3, 2)) > 1e-9;
    const int rows[3] = {0, 1, out.use_w ? 3 : 2};
    // selected clip = A * rel + t, so rel = A^-1 * (selected - t) and world = rel + camera.
    Mat4 a{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) a[i * 4 + j] = at(rows[i], j);
    }
    a[15] = 1.0;
    Mat4 inv;
    if (!Invert(a, inv)) return false;
    const double cam[3] = {c[183], c[187], c[191]};
    out.m = {};
    for (int i = 0; i < 3; ++i) {
        double translation = cam[i];
        for (int k = 0; k < 3; ++k) {
            out.m[i * 4 + k] = inv[i * 4 + k];
            translation -= inv[i * 4 + k] * at(rows[k], 3);
        }
        out.m[i * 4 + 3] = translation;
    }
    out.m[15] = 1.0;
    return true;
}

// Why G-buffer draws in an RT area were not captured (diagnostics, logged by vertex shader).
enum class Skip : uint8_t {
    Known,       ///< already cached
    Unstable,    ///< key not yet drawn in 8 frames in a row (animated, or just appeared)
    Admitted,    ///< captured this frame
    Capped,      ///< eligible, but a per-frame or arena budget is used up
    Dynamic,     ///< the mesh was seen animating: captured every frame (dynamic BLAS) instead
    AlphaTested, ///< also counted: the eligible draw's pixel shader discards (TLAS mask 0x2)
    AlphaToMask, ///< also counted: alpha to coverage enabled (TLAS mask 0x2)
    NotIndexed,
    Variant,     ///< the pipeline is not an RtCapture variant (selection rules)
    NoConstants, ///< no 864-byte scene constants seen for the vertex shader
    NoGeometry,  ///< no vertex streams
    Instances,   ///< more than 64 instances (512 for instanced map batches)
    IndexMemory, ///< index data not readable
    EmptyRange,
    Blended,     ///< colour blending without a depth write: a light shaft, not an occluder
    Count
};
inline const char* SkipName(Skip skip) {
    static constexpr const char* names[] = {
        "known",        "unstable",    "admitted",     "capped",      "dynamic",
        "discard",      "alpha to mask",
        "not indexed",  "not variant", "no constants", "no geometry", "instances",
        "index memory", "empty range", "blended"};
    return names[size_t(skip)];
}

class SkipStats {
public:
    struct Row {
        uint64_t shader{};
        Skip reason{};
        uint64_t draws{}, triangles{};
    };
    void Note(uint64_t shader, Skip reason, uint64_t triangles) {
        auto& row = rows[Key{shader, reason}];
        row.shader = shader;
        row.reason = reason;
        ++row.draws;
        row.triangles += triangles;
    }
    /// Rows by triangle count, largest first.
    std::vector<Row> Top(size_t count) const {
        std::vector<Row> out;
        out.reserve(rows.size());
        for (const auto& [key, row] : rows) out.push_back(row);
        std::sort(out.begin(), out.end(),
                  [](const Row& a, const Row& b) { return a.triangles > b.triangles; });
        if (out.size() > count) out.resize(count);
        return out;
    }
    void Clear() { rows.clear(); }
    bool Empty() const { return rows.empty(); }

private:
    struct Key {
        uint64_t shader;
        Skip reason;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            return size_t(k.shader * 0x9e3779b97f4a7c15ULL ^ uint64_t(k.reason));
        }
    };
    std::unordered_map<Key, Row, KeyHash> rows;
};

} // namespace Vulkan::Rt
