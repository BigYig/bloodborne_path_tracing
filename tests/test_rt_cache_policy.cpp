// SPDX-License-Identifier: GPL-2.0-or-later
// RT geometry cache policy (gpu/shadps4/video_core/renderer_vulkan/rt_cache_policy.h).
// The build's release flags define NDEBUG, which would compile every check below out.
#undef NDEBUG
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>
#include <vector>

#include "gpu/shadps4/video_core/renderer_vulkan/rt_cache_policy.h"
#include "gpu/shadps4/video_core/renderer_vulkan/rt_cutout_plan.h"
#include "gpu/shadps4/video_core/renderer_vulkan/rt_direct_material.h"
#include "gpu/shadps4/video_core/renderer_vulkan/rt_foliage_merge_policy.h"
#include "gpu/shadps4/video_core/renderer_vulkan/rt_lamp_grid.h"
#include "gpu/shadps4/video_core/renderer_vulkan/rt_pose_overlap.h"
#include "gpu/shadps4/video_core/renderer_vulkan/rt_tree_overlap.h"

using namespace Vulkan::Rt;

static_assert(DynamicAlphaLeaf(0, false, 0xbc03d90c, 0xdbeccd9c));
static_assert(!DynamicAlphaLeaf(-1, false, 0xbc03d90c, 0xdbeccd9c));
static_assert(DynamicAlphaLeaf(1, false, 0xbc03d90c, 0xdbeccd9c));
static_assert(DynamicAlphaLeaf(0, true, 0x3eaa5555, 0xdbeccd9c));
static_assert(!DynamicAlphaLeaf(-1, true, 0x3eaa5555, 0xdbeccd9c));
static_assert(DynamicAlphaLeaf(0, true, 0x9da6aacb, 0));
static_assert(!DynamicAlphaLeaf(0, false, 0xbc03d90c, 0));
static_assert(!DynamicAlphaLeaf(0, false, 0, 0xdbeccd9c));
// Unmarked character alpha keeps its previous lighting. A foliage mark still overrides it.
static_assert(!DynamicAlphaLeaf(0, false, 0x8747a367, 0));
static_assert(DynamicAlphaLeaf(1, false, 0x8747a367, 0));

static void TestDirectMaterials() {
    namespace D = Vulkan::Rt::DirectMaterialDetail;
    const auto check = [](uint32_t id, uint32_t info, std::span<const uint32_t> prefix,
                          std::span<const uint32_t> tail) {
        std::vector<uint32_t> words;
        for (const auto ops : {prefix, tail}) {
            for (auto op : ops) {
                words.push_back(op);
                words.push_back(0);
            }
        }
        assert(words.size() == 2 * (info & 255u));
        assert(DirectMaterialId(info, words) == id);
        // Constants vary by draw. Every operand and output register must still match.
        for (size_t i = 0; i < words.size(); i += 2) {
            words[i + 1] = 0x3f800000u;
            words[i] ^= 0x100u;
            assert(DirectMaterialId(info, words) == 0);
            words[i] ^= 0x100u;
        }
        assert(DirectMaterialId(info, words) == id);
        for (unsigned shift : {0, 8, 16, 24}) {
            assert(DirectMaterialId(info ^ (1u << shift), words) == 0);
        }
        words.pop_back();
        assert(DirectMaterialId(info, words) == 0);
        assert(DirectMaterialId(info, {}) == 0);
    };
    check(1, D::Pack(82, 67, 74, 81), D::SharedPrefix, D::Shape1Tail);
    check(2, D::Pack(44, 29, 36, 43), {}, D::Shape2);
    check(3, D::Pack(80, 65, 72, 79), D::SharedPrefix, D::Shape3Tail);
}

static void TestRebase() {
    // u16, lowest index 10, one restart in the middle of a triangle.
    const std::vector<uint16_t> indices{10, 11, 12, 13, 0xffff, 14, 15, 16, 12};
    std::vector<uint32_t> out(indices.size() * 2);
    uint32_t n = RebaseIndices(std::span<const uint16_t>(indices), 10, 7, 1, true, out.data());
    assert(n == 6);
    assert(out[0] == 0 && out[1] == 1 && out[2] == 2);
    assert(out[3] == 4 && out[4] == 5 && out[5] == 6); // 13 dropped with the restart
    // Two instances: the second is offset by the vertex count.
    n = RebaseIndices(std::span<const uint16_t>(indices.data(), 3), 10, 7, 2, false, out.data());
    assert(n == 6 && out[3] == 7 && out[4] == 8 && out[5] == 9);
    // Without restart 0xffff is an ordinary (out-of-range) index: only its triangle is dropped,
    // the next one stays aligned.
    const std::vector<uint16_t> list{10, 11, 12, 13, 0xffff, 14, 15, 16, 12};
    n = RebaseIndices(std::span<const uint16_t>(list), 10, 7, 1, false, out.data());
    assert(n == 6 && out[3] == 5 && out[4] == 6 && out[5] == 2);
    // u32
    const std::vector<uint32_t> big{100000, 100002, 100001};
    n = RebaseIndices(std::span<const uint32_t>(big), 100000, 3, 1, false, out.data());
    assert(n == 3 && out[0] == 0 && out[1] == 2 && out[2] == 1);
}

static void TestClipToWorld() {
    // A perspective camera at (100, 20, -300) looking down -z; clip = P * V * (world - cam).
    std::vector<float> c(216, 0.0f);
    const double cam[3] = {100.0, 20.0, -300.0};
    c[183] = float(cam[0]);
    c[187] = float(cam[1]);
    c[191] = float(cam[2]);
    // R = P (row-major) with a slight rotation folded in.
    const double s = std::sin(0.3), k = std::cos(0.3);
    const double view[16] = {k, 0, -s, 0, 0, 1, 0, 0, s, 0, k, 0, 0, 0, 0, 1};
    const double near = 0.05, far = 3000.0;
    const double proj[16] = {1.2, 0, 0, 0, 0, 2.1, 0, 0, 0, 0, far / (near - far), near * far / (near - far),
                             0, 0, -1, 0};
    double r[16]{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int t = 0; t < 4; ++t) r[i * 4 + j] += proj[i * 4 + t] * view[t * 4 + j];
    for (int i = 0; i < 16; ++i) c[200 + i] = float(r[i]);
    ClipToWorldTransform t;
    assert(ClipToWorld(std::span<const float, 216>(c.data(), 216), t));
    assert(t.use_w);
    const double world[3] = {130.0, 25.5, -1200.0};
    const double rel[4] = {world[0] - c[183], world[1] - c[187], world[2] - c[191], 1.0};
    float clip[4]{};
    for (int i = 0; i < 4; ++i) {
        double v = 0;
        for (int j = 0; j < 4; ++j) v += c[200 + i * 4 + j] * rel[j];
        clip[i] = float(v);
    }
    const double in[4] = {clip[0], clip[1], clip[3], 1.0};
    for (int i = 0; i < 3; ++i) {
        double back = 0;
        for (int j = 0; j < 4; ++j) back += t.m[i * 4 + j] * in[j];
        assert(std::abs(back - world[i]) < 1e-3); // float clip input, ~900 m away
    }
    // Orthographic (light camera): w row (0, 0, 0, 1), z solved instead.
    for (int i = 0; i < 16; ++i) c[200 + i] = 0.0f;
    c[200] = 0.05f; c[205] = 0.05f; c[210] = 0.008f; c[211] = 0.5f; c[215] = 1.0f;
    assert(ClipToWorld(std::span<const float, 216>(c.data(), 216), t) && !t.use_w);
    const double rel2[3] = {12.0, -3.0, 40.0};
    const double clip2[4] = {0.05 * rel2[0], 0.05 * rel2[1], 0.008 * rel2[2] + 0.5, 1.0};
    for (int i = 0; i < 3; ++i) {
        double back = 0;
        for (int j = 0; j < 4; ++j) back += t.m[i * 4 + j] * (j == 3 ? 1.0 : clip2[j]);
        assert(std::abs(back - (rel2[i] + cam[i])) < 1e-3);
    }
}

static void TestPolicy() {
    Budget budget;
    budget.new_draws_per_frame = 2;
    budget.vertices = 100;
    CachePolicy policy{budget};
    DrawKey a{.shader = 1, .instances = 1};
    DrawKey b = a, c = a, d = a;
    b.placement = 2;
    c.placement = 3;
    d.placement = 4;
    uint32_t entry = 0;
    assert(!policy.Touch(a, 1));
    assert(policy.Consider(a, 10, 30, 1, entry) == CachePolicy::Result::Admitted && entry == 0);
    assert(policy.Touch(a, 1));
    assert(policy.Consider(b, 10, 30, 1, entry) == CachePolicy::Result::Admitted && entry == 1);
    assert(policy.Consider(c, 10, 30, 1, entry) == CachePolicy::Result::FrameCap);
    policy.NextFrame();
    assert(policy.Consider(c, 10, 30, 2, entry) == CachePolicy::Result::Admitted);
    assert(policy.Entries()[2].vertex_offset == 20 && policy.Entries()[2].index_offset == 60);
    assert(policy.Consider(d, 90, 30, 2, entry) == CachePolicy::Result::Full);
    assert(policy.Consider(d, 0, 30, 2, entry) == CachePolicy::Result::Invalid);
    policy.Clear();
    assert(policy.Entries().empty() && !policy.Touch(a, 3) && policy.UsedVertices() == 0);
}

static void TestRangeAllocator() {
    RangeAllocator space{100};
    const auto a = space.Allocate(40), b = space.Allocate(40);
    assert(a && *a == 0 && b && *b == 40 && space.Used() == 80);
    assert(!space.Allocate(30));
    space.Free(*a, 40);
    const auto c = space.Allocate(30); // first fit into the freed range
    assert(c && *c == 0 && space.Used() == 70);
    const auto d = space.Allocate(10); // the freed range's tail
    assert(d && *d == 30);
    // Coalescing: freeing b and the tail merges; freeing c gives the head back to the bump.
    space.Free(*b, 40);
    space.Free(*d, 10);
    const auto e = space.Allocate(70);
    assert(e && *e == 30 && space.Used() == 100);
    space.Free(*e, 70);
    space.Free(*c, 30);
    const auto f = space.Allocate(100);
    assert(f && *f == 0);
    space.Clear();
    assert(space.Used() == 0 && space.Allocate(100));
}

static void TestEvict() {
    Budget budget;
    budget.vertices = 100;
    budget.indices = 60;
    CachePolicy policy{budget};
    DrawKey a{.shader = 1, .instances = 1};
    DrawKey b = a;
    b.placement = 2;
    uint32_t entry = 0;
    assert(policy.Consider(a, 10, 30, 1, entry) == CachePolicy::Result::Admitted && entry == 0);
    assert(policy.Consider(b, 10, 30, 1, entry) == CachePolicy::Result::Admitted && entry == 1);
    policy.NextFrame();
    DrawKey c = a;
    c.placement = 3;
    // The index arena is full until an eviction gives a range back.
    assert(policy.Consider(c, 10, 30, 2, entry) == CachePolicy::Result::Full);
    const auto evicted = policy.Entries()[0];
    const auto version = policy.DynamicVersion();
    policy.Evict(0);
    assert(policy.Entries()[0].evicted && !policy.Touch(a, 2));
    assert(policy.DynamicVersion() != version && policy.UsedVertices() == 10);
    // The range is the caller's until the GPU is done; then the key admits afresh.
    assert(policy.Consider(c, 10, 30, 2, entry) == CachePolicy::Result::Full);
    policy.FreeIndices(evicted.index_offset, evicted.indices);
    assert(policy.Consider(c, 10, 30, 2, entry) == CachePolicy::Result::Admitted && entry == 2);
    assert(policy.Entries()[2].index_offset == evicted.index_offset);
    // The evicted key itself can come back as a new entry too.
    policy.Evict(1);
    policy.FreeIndices(policy.Entries()[1].index_offset, policy.Entries()[1].indices);
    policy.NextFrame();
    assert(policy.Consider(b, 10, 30, 3, entry) == CachePolicy::Result::Admitted && entry == 3);
    // Evicting twice is harmless.
    const auto count = policy.stats.evicted;
    policy.Evict(0);
    assert(policy.stats.evicted == count);
}

// Eviction picks stale entries farthest first; the ones near the camera come last, so the
// street behind the player is not evicted on every turn.
static void TestEvictionOrder() {
    Budget budget;
    budget.new_draws_per_frame = 100;
    CachePolicy policy{budget};
    uint32_t entry = 0;
    const auto add = [&](uint64_t id, float x, uint64_t seen) {
        assert(policy.Consider({.shader = id, .instances = 1}, 3, 3, 1, entry) ==
               CachePolicy::Result::Admitted);
        auto& e = policy.Entries()[entry];
        e.min = {x, 0, 0};
        e.max = {x + 10, 10, 10};
        e.bounded = e.ready = true;
        e.last_seen = seen;
        return entry;
    };
    const uint32_t behind = add(1, -60, 10);  // 50 m behind the camera, not drawn for long
    const uint32_t distant = add(2, 300, 10); // 300 m away
    const uint32_t farther = add(3, 900, 10); // 900 m away
    const uint32_t drawn = add(4, 2000, 1990); // far, but drawn just now
    const uint32_t around = add(5, -5, 10);    // the camera is inside its box
    const auto order = policy.EvictionCandidates({0, 5, 5}, 2000, 900, 600, 120, 100.0f);
    assert(order.entries.size() == 4 && order.nearby == 2);
    assert(order.entries[0] == farther && order.entries[1] == distant);
    assert(order.entries[2] == behind && order.entries[3] == around); // near: last
    assert(std::find(order.entries.begin(), order.entries.end(), drawn) == order.entries.end());
    assert(BoxDistance(policy.Entries()[around], {0, 5, 5}) == 0.0f);
    assert(std::abs(BoxDistance(policy.Entries()[behind], {0, 5, 5}) - 50.0f) < 1e-4f);
    // Evicted and too young entries are not candidates.
    policy.Evict(farther);
    assert(policy.EvictionCandidates({0, 5, 5}, 2000, 900, 600, 120, 100.0f).entries.size() == 3);
    assert(policy.EvictionCandidates({0, 5, 5}, 2000, 900, 600, 5000, 100.0f).entries.empty());
}

// One map piece drawn by two vertex shaders (the 6a833138 batch vs 9da6aacb alone): the later
// key becomes a twin of the first entry instead of an alternative.
static void TestTwins() {
    Budget budget;
    budget.new_draws_per_frame = 100;
    CachePolicy policy{budget};
    uint32_t entry = 0;
    const DrawKey alone{.shader = 0x9da6aacb, .geometry = 7, .indices = 0x100, .placement = 1,
                        .index_count = 30, .instances = 1};
    DrawKey batch = alone;
    batch.shader = 0x6a833138;
    batch.placement = 2;
    DrawKey elsewhere = batch; // the same mesh placed somewhere else
    elsewhere.placement = 3;
    const auto add = [&](const DrawKey& key, uint64_t frame, float x) {
        policy.NextFrame();
        assert(policy.Consider(key, 10, 30, frame, entry) == CachePolicy::Result::Admitted);
        auto& e = policy.Entries()[entry];
        e.min = {x, 0, 0};
        e.max = {x + 4, 4, 4};
        e.bounded = e.ready = true;
        return entry;
    };
    const uint32_t first = add(alone, 10, 0);
    assert(!policy.TwinOf(first));
    policy.NoteBounded(first);
    const uint32_t second = add(batch, 300, 0);
    const auto twin = policy.TwinOf(second);
    assert(twin && *twin == first);
    policy.Evict(second);
    policy.Twin(batch, first);
    const uint32_t other = add(elsewhere, 300, 50);
    assert(!policy.TwinOf(other)); // another place: its own entry
    policy.NoteBounded(other);
    // The batch's draws now count as the first entry's: no alternative, nothing hidden.
    bool is_twin = false;
    assert(policy.Find(batch, 400, &is_twin) == first && is_twin);
    assert(policy.Find(alone, 500, &is_twin) == first && !is_twin);
    assert(policy.Entries()[first].last_seen == 500);
    assert(policy.Consider(batch, 10, 30, 600, entry) == CachePolicy::Result::Known);
    policy.UpdateAlternatives();
    assert(!policy.Entries()[first].hidden && policy.Alternatives() == 0);
    // Evicting the entry frees its twins' keys too: both admit afresh.
    policy.Evict(first);
    assert(!policy.Peek(batch) && !policy.Peek(alone) && policy.TwinKeys() == 0);
}

// A broken prop: fully in view, not drawn for GoneAge frames, it is gone until drawn
// again; out of view, partly in view or recently drawn, it stays.
static void TestGone() {
    Budget budget;
    budget.new_draws_per_frame = 100;
    CachePolicy policy{budget};
    uint32_t entry = 0;
    const auto add = [&](uint64_t id, std::array<float, 3> min, std::array<float, 3> max,
                         uint64_t seen) {
        assert(policy.Consider({.shader = id, .instances = 1}, 3, 3, 1, entry) ==
               CachePolicy::Result::Admitted);
        auto& e = policy.Entries()[entry];
        e.min = min;
        e.max = max;
        e.bounded = e.ready = true;
        e.last_seen = seen;
        return entry;
    };
    // Looking down -z: clip = (x, y, z, -z) of the position relative to the camera.
    const std::array<float, 16> rows{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, -1, 0};
    const std::array<float, 3> camera{0, 0, 0};
    const uint32_t broken = add(1, {-1, -1, -10}, {1, 1, -9}, 10);
    const uint32_t behind = add(2, {-1, -1, 9}, {1, 1, 10}, 10);
    const uint32_t partly = add(3, {5, -1, -10}, {15, 1, -9}, 10);
    const uint32_t drawn = add(4, {-1, -1, -20}, {1, 1, -19}, 90);
    const uint32_t far_off = add(5, {-1, -1, -60}, {1, 1, -59}, 10);
    const auto in_view = [&](const Entry& e) { return BoxInView(e, camera, rows, 40.0f); };
    const auto version = policy.DynamicVersion();
    const auto changed = policy.UpdateGone(100, in_view);
    assert(changed.size() == 1 && changed[0] == broken && policy.Entries()[broken].gone);
    assert(policy.DynamicVersion() != version);
    for (const uint32_t kept : {behind, partly, drawn, far_off}) {
        assert(!policy.Entries()[kept].gone);
    }
    // Still not drawn: stays gone. Drawn again: traced again.
    assert(policy.UpdateGone(101, in_view).empty() && policy.Entries()[broken].gone);
    assert(policy.Find({.shader = 1, .instances = 1}, 102) == broken);
    // The draw itself clears it, for the same frame's TLAS builds.
    assert(!policy.Entries()[broken].gone && policy.TakeDrawnAgain() == std::vector{broken});
    assert(policy.UpdateGone(102, in_view).empty() && !policy.Entries()[broken].gone);
    // An orthographic camera (no w row) sees nothing.
    const std::array<float, 16> ortho{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    assert(!BoxInView(policy.Entries()[broken], camera, ortho, 40.0f));
}

// A far LOD: a coarse piece over a district, no longer drawn, with a denser piece inside its
// box drawn steadily since, is superseded until drawn again or until that piece leaves. A piece
// drawn together with the dense one, a recent one, a dense one not inside and a building drawn
// again soon after a prop inside it came into view stay.
static void TestSuperseded() {
    Budget budget;
    budget.new_draws_per_frame = 100;
    CachePolicy policy{budget};
    uint32_t entry = 0;
    const auto add = [&](uint64_t id, uint32_t triangles, std::array<float, 3> min,
                         std::array<float, 3> max) {
        assert(policy.Consider({.shader = id, .instances = 1}, 3, triangles * 3, 1, entry) ==
               CachePolicy::Result::Admitted);
        auto& e = policy.Entries()[entry];
        e.min = min;
        e.max = max;
        e.bounded = e.ready = true;
        return entry;
    };
    const auto draw = [&](uint64_t id, uint64_t frame) {
        return policy.Find({.shader = id, .instances = 1}, frame);
    };
    // A coarse piece of 3380 triangles over 93 x 111 m vs a detailed one of 5921 over 24 x 24 m.
    const uint32_t far_lod = add(1, 3380, {-246, -63, -111}, {-153, -18, 0});
    const uint32_t street = add(2, 5921, {-214, -27, -25}, {-190, -26, -1});
    const uint32_t together = add(3, 3000, {-300, -30, -50}, {-250, -20, 50}); // drawn with it
    const uint32_t outside = add(4, 5921, {0, -27, 0}, {24, -26, 24});
    const uint32_t coarse = add(5, 3380, {0, -63, 0}, {93, -18, 111}); // drawn with `outside`
    const uint32_t building = add(6, 3000, {100, 0, 100}, {112, 25, 112});
    const uint32_t prop = add(7, 6415, {105, 5, 105}, {107, 9, 107});
    std::vector<uint64_t> superseded_at;
    std::vector<uint32_t> changed;
    const auto update = [&](uint64_t frame) {
        const auto now = policy.UpdateSuperseded(frame);
        changed.insert(changed.end(), now.begin(), now.end());
        if (std::find(now.begin(), now.end(), far_lod) != now.end()) {
            superseded_at.push_back(frame);
        }
    };
    for (uint64_t f = 2; f <= 200; ++f) {
        if (f <= 10) {
            draw(1, f);
            draw(3, f);
        } else {
            draw(2, f); // the street from 11 on: the far LOD's last draw was 10
        }
        draw(4, f);
        draw(5, f);
        if (f <= 10 || f >= 100) {
            draw(6, f); // the building: out of view from 11, back at 100
        }
        if (f >= 60) {
            draw(7, f); // the prop inside it from 60
        }
        update(f);
    }
    assert(changed.size() == 1 && changed[0] == far_lod);
    // Not before the street had been drawn SupersededAge frames (from 11).
    assert(superseded_at.size() == 1 && superseded_at[0] >= 11 + CachePolicy::SupersededAge);
    assert(policy.Entries()[far_lod].superseded && policy.Entries()[far_lod].superseded_by == street);
    for (const uint32_t kept : {street, together, outside, coarse, building, prop}) {
        assert(!policy.Entries()[kept].superseded);
    }
    // Drawn again: traced again.
    draw(1, 300);
    assert(policy.UpdateSuperseded(300).size() == 1 && !policy.Entries()[far_lod].superseded);
    // Superseded again once the street alone is drawn; the street evicted: traced again.
    for (uint64_t f = 301; f <= 400; ++f) {
        draw(2, f);
        policy.UpdateSuperseded(f);
    }
    assert(policy.Entries()[far_lod].superseded);
    policy.Evict(street);
    assert(policy.UpdateSuperseded(401).size() == 1 && !policy.Entries()[far_lod].superseded);
    // Stale: a far LOD not drawn for SupersededStaleAge frames is superseded by a
    // denser piece inside it drawn now, even one the game culls every other frame (never
    // SupersededAge draws without a break); not before it is stale.
    const uint32_t stale_lod = add(8, 3380, {400, -63, 0}, {493, -18, 111});
    const uint32_t flicker = add(9, 5921, {420, -27, 20}, {444, -26, 44});
    draw(8, 1000);
    const uint64_t stale_from = 1000 + CachePolicy::SupersededStaleAge;
    for (uint64_t f = 1001; f < stale_from; ++f) {
        if (f % 2 == 0) {
            draw(9, f);
        }
        policy.UpdateSuperseded(f);
        assert(!policy.Entries()[stale_lod].superseded);
    }
    for (uint64_t f = stale_from; f <= stale_from + 2 * CachePolicy::SupersededSlices; ++f) {
        if (f % 2 == 0) {
            draw(9, f);
        }
        policy.UpdateSuperseded(f);
    }
    assert(policy.Entries()[stale_lod].superseded &&
           policy.Entries()[stale_lod].superseded_by == flicker);
    // Drawn again (the player far away once more): traced again.
    draw(8, 2000);
    policy.UpdateSuperseded(2000);
    assert(!policy.Entries()[stale_lod].superseded);
}

static void TestLod() {
    Budget budget;
    budget.new_draws_per_frame = 100;
    CachePolicy policy{budget};
    uint32_t entry = 0;
    const auto add = [&](uint64_t id, uint64_t frame, float x0, float x1) {
        policy.NextFrame();
        assert(policy.Consider({.shader = id, .instances = 1}, 3, 3, frame, entry) ==
               CachePolicy::Result::Admitted);
        auto& e = policy.Entries()[entry];
        e.min = {x0, 0, 0};
        e.max = {x1, 2, 2};
        e.bounded = true;
    };
    add(1, 10, 0, 10);   // object, near detail
    add(2, 10, 0, 10);   // a submesh created in the same frame: not a LOD pair
    add(3, 500, 0, 9.8f); // appears later with nearly the same box: LOD
    add(4, 500, 50, 60); // appears later elsewhere: new geometry
    const auto report = policy.Lod(0.9, 60);
    assert(report.bounded == 4 && report.pairs == 2 && report.later_triangles == 1);
    assert(BoxIou(policy.Entries()[0], policy.Entries()[3]) == 0.0);
}

static void TestAlternatives() {
    Budget budget;
    budget.new_draws_per_frame = 100;
    CachePolicy policy{budget};
    uint32_t entry = 0;
    const auto add = [&](uint64_t id, uint64_t frame, float x0, float x1) {
        policy.NextFrame();
        assert(policy.Consider({.shader = id, .instances = 1}, 3, 3, frame, entry) ==
               CachePolicy::Result::Admitted);
        auto& e = policy.Entries()[entry];
        e.min = {x0, 0, 0};
        e.max = {x1, 2, 2};
        e.bounded = true;
        policy.NoteBounded(entry);
        return entry;
    };
    const auto draw = [&](uint64_t id, uint64_t frame) {
        assert(policy.Find({.shader = id, .instances = 1}, frame));
    };
    const uint32_t near = add(1, 10, 0, 10);   // the near version
    const uint32_t wall = add(2, 10, 0, 10);   // created with it: no pair
    const uint32_t decal = add(5, 300, 0, 10); // later, same box, drawn with the near version
    assert(policy.Alternatives() == 2); // with 1 and 2, until drawn together
    draw(1, 300);
    draw(2, 300);
    draw(5, 300);
    assert(policy.UpdateAlternatives().empty() && policy.Alternatives() == 0);
    // The far version: the near one and the wall stop being drawn.
    const uint32_t far = add(3, 500, 0, 9.8f);
    const uint64_t version = policy.DynamicVersion();
    auto changed = policy.UpdateAlternatives();
    assert(policy.Entries()[near].hidden && policy.Entries()[wall].hidden);
    assert(!policy.Entries()[far].hidden && policy.DynamicVersion() != version);
    // Back near: the near version (and the wall, decal) drawn again in one frame, the far not.
    draw(1, 900);
    draw(2, 900);
    draw(5, 900);
    changed = policy.UpdateAlternatives();
    assert(!policy.Entries()[near].hidden && !policy.Entries()[wall].hidden);
    assert(policy.Entries()[far].hidden && !policy.Entries()[decal].hidden);
    // Drawn together once: no longer alternatives, both traced.
    draw(3, 1000);
    draw(1, 1000);
    draw(2, 1000);
    draw(5, 1000);
    policy.UpdateAlternatives();
    assert(!policy.Entries()[far].hidden && policy.Alternatives() == 0);
}

static void TestStable() {
    CachePolicy policy;
    const DrawKey still{.shader = 1, .instances = 1};
    for (uint64_t frame = 10; frame < 17; ++frame) {
        assert(!policy.Stable(still, frame, 8));
        assert(!policy.Stable(still, frame, 8)); // drawn twice a frame: same streak
    }
    assert(policy.Stable(still, 17, 8)); // eighth frame in a row
    // A moving prop: a new palette (key) every frame never qualifies.
    for (uint64_t frame = 10; frame < 40; ++frame) {
        assert(!policy.Stable({.shader = 2, .placement = frame, .instances = 1}, frame, 8));
    }
    // A gap restarts the streak.
    const DrawKey gap{.shader = 3, .instances = 1};
    for (uint64_t frame = 1; frame < 6; ++frame) assert(!policy.Stable(gap, frame, 8));
    for (uint64_t frame = 7; frame < 14; ++frame) assert(!policy.Stable(gap, frame, 8));
    assert(policy.Stable(gap, 14, 8));
    policy.TrimStreaks(100);
}

static void TestDynamic() {
    Budget budget;
    budget.new_draws_per_frame = 100;
    CachePolicy policy{budget};
    // A character captured while it held still in a loading pose.
    const DrawKey pose{.shader = 7, .placement = 1, .instances = 1};
    uint32_t entry = 0;
    assert(policy.Consider(pose, 3, 3, 1, entry) == CachePolicy::Result::Admitted);
    const uint64_t version = policy.DynamicVersion();
    // It starts moving: a new palette every frame, unstable each time.
    for (uint64_t frame = 100; frame < 100 + CachePolicy::DynamicFrames; ++frame) {
        DrawKey moving = pose;
        moving.placement = frame;
        assert(!policy.Stable(moving, frame, 8));
        policy.NoteUnstable(moving, frame);
        assert(!policy.IsDynamic(pose));
    }
    DrawKey moving = pose;
    moving.placement = 999;
    policy.NoteUnstable(moving, 100 + CachePolicy::DynamicFrames);
    assert(policy.IsDynamic(pose) && policy.Entries()[0].dynamic);
    assert(policy.DynamicVersion() != version && policy.DynamicMeshes() == 1);
    // A static mesh with new placements appearing now and then never becomes dynamic.
    const DrawKey prop{.shader = 8, .instances = 1};
    for (uint64_t frame = 1; frame < 1000; frame += 50) {
        for (uint64_t f = frame; f < frame + 8; ++f) {
            DrawKey placed = prop;
            placed.placement = frame;
            policy.NoteUnstable(placed, f);
        }
    }
    assert(!policy.IsDynamic(prop));
}

// An instanced crowd (the Dream's messengers): 2 or 3 per draw, a new bone palette every frame.
// PrepareDraw notes it with one instance; once it is animated, every instance count is dynamic.
static void TestDynamicCrowd() {
    CachePolicy policy;
    const DrawKey crowd{.shader = 9, .indices = 0x1000, .index_count = 3594, .instances = 1};
    for (uint64_t frame = 100; frame <= 100 + CachePolicy::DynamicFrames; ++frame) {
        DrawKey noted = crowd;
        noted.placement = frame;
        policy.NoteUnstable(noted, frame);
    }
    DrawKey two = crowd, three = crowd;
    two.instances = 2;
    three.instances = 3;
    three.placement = 5;
    assert(policy.IsDynamic(two) && policy.IsDynamic(three));
    // Another mesh of the same shader is not.
    DrawKey other = two;
    other.indices = 0x2000;
    assert(!policy.IsDynamic(other));
}

static void TestSamePoseRegion() {
    const std::array<float, 6> body{175.58f, 1092.75f, -51.09f, 179.23f, 1095.64f, -46.37f};
    const std::array<float, 6> other_part{175.73f, 1092.75f, -50.65f, 179.34f, 1095.63f, -46.35f};
    assert(SamePoseRegion(body, other_part) && SamePoseRegion(other_part, body));

    const std::array<float, 6> held{0, 0, 0, 2, 2, 2};
    assert(SamePoseRegion(held, {0.2f, 0.08f, -0.2f, 2.2f, 2.08f, 1.8f}));
    assert(!SamePoseRegion(held, {0, 0, 3, 2, 2, 5})); // same footprint, separate depth
    assert(!SamePoseRegion(held, {1.75f, 0, 0, 3.75f, 2, 2})); // adjoining bodies
    assert(!SamePoseRegion(held, {2, 0, 0, 4, 2, 2})); // face contact only
    assert(!SamePoseRegion(held, {0.8f, 0, 0, 2.8f, 2, 2})); // weak overlap along one axis
    assert(!SamePoseRegion(held, {0.5f, 0.5f, 0.5f, 2.5f, 2.5f, 2.5f})); // weak volume match
    assert(!SamePoseRegion(held, {0, 0, 0, 0.2f, 0.2f, 0.2f})); // small enclosed item

    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    const std::array<std::array<float, 6>, 5> invalid_boxes{{
        {0, 0, 0, 2, 0, 2},
        {0, 0, 0, 2, -1, 2},
        {0, nan, 0, 2, 2, 2},
        {0, 0, 0, 2, 2, infinity},
        {0, 0, 0, 2, 200, 2},
    }};
    for (const auto& invalid : invalid_boxes) {
        assert(!SamePoseRegion(invalid, invalid));
        assert(!SamePoseRegion(invalid, held) && !SamePoseRegion(held, invalid));
    }
}

static void TestTreeReplacement() {
    Entry tree{};
    tree.key.shader = 0x3eaa5555u;
    tree.key.instances = 1;
    tree.pixel_shader = 0xdbeccd9cu;
    tree.ready = tree.bounded = tree.alpha_tested = tree.alpha = true;
    tree.vertices = 1208;
    tree.indices = 833 * 3;
    tree.min = {179.85f, 1094.62f, -51.20f};
    tree.max = {184.04f, 1101.10f, -46.26f};
    tree.last_seen = 20;
    constexpr uint64_t measured = 100;
    const std::array<float, 6> live{179.93f, 1094.59f, -51.04f, 184.41f, 1101.19f, -46.20f};
    assert(IsLiveTreeBatch(0xbc03d90c, tree.pixel_shader));
    assert(!IsLiveTreeBatch(tree.key.shader, tree.pixel_shader));
    assert(!IsLiveTreeBatch(0xbc03d90c, 0));
    assert(TreeReplaces(tree, 833, 1208, live, measured));
    assert(!TreeReplaces(tree, 832, 1208, live, measured));
    assert(!TreeReplaces(tree, 833, 1209, live, measured));
    assert(!TreeReplaces(tree, 833, 1208, live, tree.last_seen));

    auto different = live;
    different[2] += 4.0f;
    different[5] += 4.0f;
    assert(!TreeReplaces(tree, 833, 1208, different, measured));
    different = live;
    different[3] += 20.0f; // Wide bounds shared by several trees.
    assert(!TreeReplaces(tree, 833, 1208, different, measured));
    different[3] = std::numeric_limits<float>::infinity();
    assert(!TreeReplaces(tree, 833, 1208, different, measured));
    different = live;
    different[3] = different[0];
    assert(!TreeReplaces(tree, 833, 1208, different, measured));

    auto inactive = tree;
    inactive.evicted = true;
    assert(!TreeReplaces(inactive, 833, 1208, live, measured));
    inactive = tree;
    inactive.ready = false;
    assert(!TreeReplaces(inactive, 833, 1208, live, measured));
    inactive = tree;
    inactive.created_frame = measured;
    assert(!TreeReplaces(inactive, 833, 1208, live, measured));
    inactive = tree;
    inactive.key.shader = 0x9da6aacbu;
    assert(!TreeReplaces(inactive, 833, 1208, live, measured));
    inactive = tree;
    inactive.alpha = false;
    assert(!TreeReplaces(inactive, 833, 1208, live, measured));
    inactive = tree;
    inactive.max[0] = std::numeric_limits<float>::quiet_NaN();
    assert(!TreeReplaces(inactive, 833, 1208, live, measured));
}

static void TestForwardPane() {
    // The picker needs a nonempty list of complete triangles.
    for (const uint32_t index_count : {0u, 1u, 2u, 49u, 4607u}) {
        assert(!IsForwardPane(ForwardPaneVS, ForwardPanePS, index_count));
    }
    assert(ForwardPaneMask(false, false) == 0x40);
    assert(ForwardPaneMask(true, false) == 0x20);
    assert(ForwardPaneMask(false, true) == 0x41);
    assert(ForwardPaneMask(true, true) == 0x20);

    // Identical bounds and geometry must not turn a transparent layer into the wall
    // it covers, whichever draw enters the cache first.
    for (const uint32_t index_count : {3u, 48u, 51u, 78u, 384u, 2592u, 4608u}) {
        assert(IsForwardPane(0xc6cdba2b, 0x6720ae0d, index_count));
        assert(!IsForwardPane(0x9da6aacb, ForwardPanePS, index_count));
        assert(!IsForwardPane(ForwardPaneVS, 0xbb10e440, index_count));
        for (bool pane_first : {false, true}) {
            CachePolicy policy{Budget{}};
            for (int i = 0; i < 2; ++i) {
                const bool pane = (i == 0) == pane_first;
                DrawKey key{.shader = pane ? ForwardPaneVS : 0x9da6aacbu, .geometry = 42,
                            .indices = 100, .index_count = index_count, .instances = 1};
                uint32_t index = 0;
                policy.NextFrame();
                assert(policy.Consider(key, 24, index_count, 1 + 100 * i, index) ==
                       CachePolicy::Result::Admitted);
                auto& e = policy.Entries()[index];
                e.pixel_shader = pane ? ForwardPanePS : 0xbb10e440u;
                e.bounded = e.ready = true;
                e.max = {1, 2, 3};
                assert(!policy.TwinOf(index));
                policy.NoteBounded(index);
            }
            assert(policy.Alternatives() == 0);
        }
    }
}

static void TestMeshVisibilityRuns() {
    // A packed draw has an offset into the instance list. Each copy must keep its original
    // index even when the first, last or every copy is hidden.
    constexpr uint32_t base = 37;
    for (uint32_t mask = 0; mask < 256; ++mask) {
        std::array<uint8_t, 8> hidden{};
        for (uint32_t i = 0; i < hidden.size(); ++i) {
            hidden[i] = (mask >> i) & 1;
        }
        uint32_t next = base;
        ForEachMeshRun(hidden, base, [&](uint32_t first, uint32_t count, bool skip) {
            assert(first == next && count > 0 && first + count <= base + hidden.size());
            assert(first == base || hidden[first - base - 1] != skip);
            for (uint32_t i = 0; i < count; ++i) {
                assert(hidden[first + i - base] == skip);
            }
            next += count;
        });
        assert(next == base + hidden.size());
    }
    ForEachMeshRun({}, base, [](auto...) { assert(false); });
}

static void TestFoliageMergePolicy() {
    Entry e{};
    e.ready = e.alpha = e.alpha_tested = e.bounded = e.shape.measured = true;
    e.shape.area = 1.0f;
    e.vertex_offset = 105;
    e.alpha_vertex_offset = 5;
    e.vertices = 3;
    e.index_offset = 17;
    e.indices = 3;
    e.max = {1.0f, 1.0f, 1.0f};
    const auto eligible = [](const Entry& entry) { return CanMergeFoliage(entry, 100, 8, 20); };
    assert(eligible(e));

    for (const auto flag : {&Entry::hidden, &Entry::gone, &Entry::superseded, &Entry::dynamic,
                            &Entry::movable, &Entry::probation, &Entry::evicted}) {
        auto other = e;
        other.*flag = true;
        assert(!eligible(other));
    }
    auto other = e;
    other.shape.sheet = true;
    assert(!eligible(other));
    other = e;
    other.alpha = false;
    assert(!eligible(other));
    other = e;
    other.min[0] = std::numeric_limits<float>::quiet_NaN();
    assert(!eligible(other));
    other = e;
    other.vertex_offset = 5;
    assert(!eligible(other));
    other = e;
    ++other.index_offset;
    assert(!eligible(other));
    other = e;
    other.key.shader = 0x3eaa5555u;
    other.pixel_shader = 0xdbeccd9cu;
    other.key.instances = 1;
    assert(!eligible(other));

    assert(FoliagePositionsStable(75, 0, 15, 60));
    assert(!FoliagePositionsStable(75, 75, 15, 60));
    assert(!FoliagePositionsStable(150, 75, 15, 60));
    assert(!FoliagePositionsStable(134, 75, 75, 60));
    assert(FoliagePositionsStable(135, 75, 75, 60));
}

static void TestCutoutMasks() {
    Entry leaf{};
    leaf.ready = leaf.alpha = leaf.alpha_tested = leaf.shape.measured = true;
    leaf.vertex_offset = CutoutPlan::WorldRingVertices;
    leaf.shape.area = 1.0f;
    leaf.vertices = 3;
    leaf.indices = 3;
    std::array entries{leaf, leaf};
    std::bitset<512> copied;
    CutoutPlan plan;
    assert(plan.Update(entries, 1, copied) && plan.jobs.empty());
    copied.set(0);
    assert(plan.Update(entries, 1, copied) && plan.table[1].count == 1);
    assert(!plan.Update(entries, 1, copied));

    // A reused slot must lose its previous mask even when earlier work fills the budget.
    entries[0].indices = 8193 * 3;
    ++entries[0].serial;
    ++entries[1].serial;
    assert(plan.Update(entries, 1, copied) && plan.table[1].count == 0);
    assert(plan.table[0].count == 8192 && plan.jobs.size() == 1);
    const auto base = plan.table[0].base;
    assert(plan.Update(entries, 1, copied) && plan.table[0].count == 8193);
    assert(plan.jobs[0].first == 8192 && plan.jobs[0].base == base);
    entries[1].evicted = true;
    assert(plan.Update(entries, 1, copied) && plan.table[1].count == 0);
    assert(plan.Update(entries, 2, copied) && plan.table[0].base == CutoutPlan::Entries);
    assert(plan.table[0].count == 8192);
    copied.reset();
    assert(plan.Update(entries, 2, copied) && plan.table[0].count == 0);
}

static void TestLampGrid() {
    const auto contains = [](const LampGrid::Grid& grid, const std::array<float, 3>& point,
                             uint32_t slot) {
        for (uint32_t axis = 0; axis < 3; ++axis) {
            const float relative = point[axis] - grid.origin[axis];
            const auto bin = uint32_t(std::clamp(std::floor(relative), 0.0f, 127.0f));
            if ((grid.masks[128 * axis + bin][slot / 32] & (uint32_t{1} << (slot % 32))) == 0) {
                return false;
            }
        }
        return true;
    };
    const std::array<float, 3> camera{0.9f, -0.2f, 10.25f};
    const auto empty = LampGrid::Build(camera, nullptr, nullptr, 0, 1);
    assert((empty.origin == std::array<float, 4>{-64, -65, -54, 1}));
    for (const auto& mask : empty.masks) {
        assert((mask == std::array<uint32_t, 8>{}));
    }
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    assert(LampGrid::Build({nan, 0, 0}, nullptr, nullptr, 0, 1).origin[3] == 0);
    assert(LampGrid::Build({0, 1.0e20f, 0}, nullptr, nullptr, 0, 1).origin[3] == 0);
    assert(LampGrid::Build(camera, nullptr, nullptr, 0, 0).origin[3] == 0);

    std::array<float, 12 * 256> lights{};
    std::array<float, 12 * 256> shapes{};
    for (uint32_t slot = 0; slot < 256; ++slot) {
        lights[12 * slot] = (slot & 1) ? -200.0f : 200.0f;
        lights[12 * slot + 3] = 4.0f;
    }
    const auto edges = LampGrid::Build(camera, lights.data(), shapes.data(), 256, 2);
    assert(edges.origin[3] == 2);
    for (uint32_t slot : {0u, 31u, 32u, 127u, 128u, 255u}) {
        const float side = (slot & 1) ? -1.0f : 1.0f;
        assert(contains(edges, {side * 1e6f, 0, 0}, slot));
        assert(!contains(edges, {-side * 1e6f, 0, 0}, slot));
        assert(!contains(edges, {0, 0, 0}, slot));
    }

    // A lamp that crosses a bin boundary or moves away must use its current position.
    lights[0] = 0.5f;
    auto moved = LampGrid::Build(camera, lights.data(), shapes.data(), 1, 1);
    assert(contains(moved, {std::nextafter(0.0f, -1.0f), 0, 0}, 0));
    assert(contains(moved, {1.0f, 0, 0}, 0));
    assert(!contains(moved, {2.0f, 0, 0}, 0));
    lights[0] = 3.5f;
    moved = LampGrid::Build(camera, lights.data(), shapes.data(), 1, 1);
    assert(!contains(moved, {0, 0, 0}, 0));
    assert(contains(moved, {3.0f, 0, 0}, 0));
    assert(!contains(moved, {3.0f, 0, 0}, 1));

    // Remove only the explicit dark marker. A live lamp can have the same very short reach.
    constexpr float dark_k = 1.0e12f;
    lights[3] = dark_k;
    const std::array<float, 3> centre{lights[0], 0, 0};
    const auto dark = LampGrid::Build(camera, lights.data(), shapes.data(), 1, 1, dark_k);
    for (const auto& mask : dark.masks) {
        assert(mask[0] == 0);
    }
    const auto no_marker = LampGrid::Build(camera, lights.data(), shapes.data(), 1, 1);
    assert(contains(no_marker, centre, 0));
    for (uint32_t component : {4u, 5u, 6u, 8u, 9u, 10u}) {
        lights[component] = 1.0f;
        const auto bright = LampGrid::Build(camera, lights.data(), shapes.data(), 1, 1, dark_k);
        assert(contains(bright, centre, 0));
        assert(!contains(bright, {0, 0, 0}, 0));
        lights[component] = 0.0f;
    }
    lights[3] = std::numeric_limits<float>::max();
    const auto short_range = LampGrid::Build(camera, lights.data(), shapes.data(), 1, 1, dark_k);
    assert(contains(short_range, centre, 0));
    assert(!contains(short_range, {0, 0, 0}, 0));

    // Bad inputs keep the slot available everywhere, including interior bins.
    for (float bad_k : {0.0f, -1.0f, nan, inf, std::numeric_limits<float>::denorm_min()}) {
        lights[3] = bad_k;
        const auto invalid = LampGrid::Build(camera, lights.data(), shapes.data(), 1, 1, dark_k);
        for (const auto& mask : invalid.masks) {
            assert(mask[0] == 1);
        }
    }
    lights[3] = 4;
    for (auto* field : {&lights[0], &shapes[3], &shapes[4], &shapes[7], &shapes[8]}) {
        const float original = *field;
        for (float invalid_value : {nan, inf, 1.0e20f}) {
            *field = invalid_value;
            const auto invalid = LampGrid::Build(camera, lights.data(), shapes.data(), 1, 1);
            for (const auto& mask : invalid.masks) {
                assert(mask[0] == 1);
            }
        }
        *field = original;
    }

    // Sample the actual volume of point lamps, sprite balls and panels at different origins.
    std::mt19937 rng{3478};
    std::uniform_real_distribution<float> unit{-1.0f, 1.0f};
    for (const std::array<float, 3> eye : {camera, std::array<float, 3>{-10000, 9000, -341}}) {
        for (uint32_t slot = 0; slot < 256; ++slot) {
            auto* light = lights.data() + 12 * slot;
            auto* shape = shapes.data() + 12 * slot;
            const float radius = 0.1f + 4.0f * std::abs(unit(rng));
            light[3] = 1.0f / (radius * radius);
            shape[3] = slot % 3 == 1 ? light[3] * 0.25f : 0.0f;
            shape[7] = slot % 3 == 2 ? 1.0f : 0.0f;
            for (uint32_t axis = 0; axis < 3; ++axis) {
                light[axis] = eye[axis] + 80.0f * unit(rng);
                shape[axis] = axis == 1 ? 1.0f : 0.0f;
                shape[4 + axis] = 3.0f * unit(rng);
                shape[8 + axis] = 3.0f * unit(rng);
            }
        }
        const auto grid = LampGrid::Build(eye, lights.data(), shapes.data(), 256, 1);
        for (uint32_t slot = 0; slot < 256; ++slot) {
            const auto* light = lights.data() + 12 * slot;
            const auto* shape = shapes.data() + 12 * slot;
            const bool panel = shape[3] > 0;
            const bool ball = shape[7] > 0;
            const float radius = 1.0f / std::sqrt(panel ? shape[3] : light[3]);
            for (uint32_t axis = 0; axis < 3; ++axis) {
                for (float side : {-1.0f, 1.0f}) {
                    std::array<float, 3> point{light[0], light[1], light[2]};
                    point[axis] += side * radius;
                    if (panel) {
                        point[axis] += side * (std::abs(shape[4 + axis]) +
                                               std::abs(shape[8 + axis])) + 0.01f * shape[axis];
                    }
                    if (ball) {
                        point[axis] += side * std::abs(shape[4 + axis]);
                    }
                    assert(contains(grid, point, slot));
                }
            }
            for (int sample = 0; sample < 24; ++sample) {
                std::array<float, 3> direction{unit(rng), unit(rng), unit(rng)};
                const float ray_scale = radius / std::max(1.0f, std::hypot(
                    direction[0], direction[1], direction[2]));
                const float width = unit(rng), height = unit(rng);
                std::array<float, 3> point{};
                for (uint32_t axis = 0; axis < 3; ++axis) {
                    point[axis] = light[axis] + ray_scale * direction[axis];
                    if (panel) {
                        point[axis] += width * shape[4 + axis] + height * shape[8 + axis] +
                                       0.01f * shape[axis];
                    }
                    if (ball) {
                        point[axis] += shape[4 + axis] * direction[axis] * 0.5773502f;
                    }
                }
                assert(contains(grid, point, slot));
            }
        }
    }
}

int main() {
    TestLampGrid();
    TestDirectMaterials();
    TestCutoutMasks();
    TestFoliageMergePolicy();
    TestMeshVisibilityRuns();
    TestSamePoseRegion();
    TestTreeReplacement();
    TestForwardPane();
    TestDynamic();
    TestDynamicCrowd();
    TestStable();
    TestLod();
    TestAlternatives();
    TestRebase();
    TestClipToWorld();
    TestPolicy();
    TestRangeAllocator();
    TestEvict();
    TestEvictionOrder();
    TestTwins();
    TestGone();
    TestSuperseded();
    std::puts("rt cache policy: ok");
}
