// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone CPU regression checks: no game, Vulkan device or window required.
#include <array>
#include <cassert>
#include <cstdio>
#include "gpu/shadps4/video_core/renderer_vulkan/motion_history.h"

using namespace Vulkan::Motion;

void CheckStaggeredIndexRanges() {
    IndexRangeCache cache;
    cache.SetStaggered(true);
    constexpr auto period = IndexRangeCache::Revalidate;
    constexpr uint64_t meshes = 5 * period;
    const auto scan = [] { return IndexRangeCache::Result{{4, 3}, 99}; };
    const auto visit = [&](uint64_t frame) {
        for (uint64_t id = 0; id < meshes; ++id) {
            const IndexRangeCache::Key mesh{.address = id, .count = 3, .index_size = 2};
            cache.Get(mesh, frame, scan);
            cache.Get(mesh, frame, scan);
        }
    };
    visit(0);
    assert(cache.stats.scans == meshes && cache.stats.hits == meshes);
    for (uint64_t frame = 1; frame <= 2 * period; ++frame) {
        const auto before = cache.stats.scans;
        visit(frame);
        assert(cache.stats.scans - before == meshes / period);
    }
    assert(cache.stats.stale == 0);

    IndexRangeCache weighted;
    weighted.SetStaggered(true);
    uint64_t scanned_mesh = 0;
    const auto scan_mesh = [&](const IndexRangeCache::Key& mesh, uint64_t frame) {
        weighted.Get(mesh, frame, [&] {
            scanned_mesh = mesh.address;
            return scan();
        });
    };
    for (uint64_t id = 0; id < period; ++id) {
        scan_mesh({.address = id, .count = 0x60000000, .index_size = id == 1 ? 2u : 4u}, 0);
    }
    const IndexRangeCache::Key small{.address = period, .count = 3, .index_size = 2};
    scan_mesh(small, 0);
    const auto before = weighted.stats.scans;
    scan_mesh(small, 0);
    assert(weighted.stats.scans == before);
    scan_mesh(small, 1);
    assert(weighted.stats.scans == before + 1 && scanned_mesh == small.address);
}

void CheckIndexRangeSwitches() {
    IndexRangeCache cache;
    constexpr auto period = IndexRangeCache::Revalidate;
    const IndexRangeCache::Key first{.address = 1, .count = 3, .index_size = 2};
    auto mesh = first;
    mesh.restart = true;
    uint64_t topology = 99;
    const auto scan = [&] { return IndexRangeCache::Result{{4, 3}, topology}; };
    cache.Get(first, 0, scan);
    cache.Get(mesh, 0, scan);
    assert(cache.Size() == 2 && cache.stats.scans == 2);

    cache.SetStaggered(true);
    cache.Get(mesh, 0, scan);
    assert(cache.stats.scans == 2);
    ++topology;
    assert(cache.Get(mesh, 1, scan).topology == topology);
    assert(cache.stats.scans == 3 && cache.stats.stale == 1);
    cache.SetStaggered(false);
    cache.Get(mesh, 1, scan);
    cache.Get(mesh, period - 1, scan);
    assert(cache.stats.scans == 3);
    cache.Get(mesh, period, scan);
    assert(cache.stats.scans == 4);
    cache.SetStaggered(true);
    cache.Get(mesh, period, scan);
    assert(cache.stats.scans == 4);
    cache.Get(mesh, period + 1, scan);
    assert(cache.stats.scans == 5);

    ++topology;
    assert(cache.Get(mesh, 2 * period + 4, scan).topology == topology);
    assert(cache.stats.scans == 6 && cache.stats.stale == 2);
    cache.Get(mesh, 3 * period, scan);
    assert(cache.stats.scans == 6);
    cache.SetStaggered(false);
    assert(cache.Get(mesh, 3 * period, scan).topology == topology);
    assert(cache.stats.scans == 7);

    IndexRangeCache trimmed;
    const auto key = [](uint64_t id) {
        return IndexRangeCache::Key{.address = id, .count = 3, .index_size = 2};
    };
    for (uint64_t id = 0; id <= period; ++id) {
        trimmed.Get(key(id), 0, scan);
    }
    for (uint64_t id = 1; id < period; ++id) {
        trimmed.Get(key(id), 1, scan);
    }
    const auto reinsert = IndexRangeCache::Unused + 1;
    trimmed.Trim(reinsert);
    assert(trimmed.Size() == period - 1);
    trimmed.SetStaggered(true);
    ++topology;
    assert(trimmed.Get(key(0), reinsert, scan).topology == topology);
    assert(trimmed.Size() == period && trimmed.stats.stale == 0);
    const auto before = trimmed.stats.scans;
    const auto next_phase_zero = reinsert - reinsert % period + period;
    trimmed.Get(key(0), next_phase_zero - 1, scan);
    assert(trimmed.stats.scans == before);
    trimmed.Get(key(0), next_phase_zero, scan);
    assert(trimmed.stats.scans == before + 1);
}

int main() {
    const std::array<uint16_t, 5> indices{1000, 1007, 1002, 1007, UINT16_MAX};
    const auto range = IndexedRange(std::span(indices), -900, true);
    assert(range.first == 100 && range.count == 8);
    assert(IndexedRange(std::span(indices), -1001, true).count == 0);
    assert(IndexedRange(std::span(indices), 0, false).count == 64536);
    const std::array<uint32_t, 3> large{100000, 100003, UINT32_MAX};
    assert(IndexedRange(std::span(large), 7, true).count == 4);
    assert(IndexedRange(std::span(large), INT32_MAX, true).count == 0);
    const std::array<uint16_t, 1> restart{UINT16_MAX};
    assert(IndexedRange(std::span(restart), 0, true).count == 0);
    assert(IndexedRange(std::span<const uint16_t>{}, 0, false).count == 0);

    Draw draw{.shader = 1, .geometry = 2, .indices = 3, .topology = 4,
              .index_count = 5, .instances = 2, .first_instance = 100,
              .vertices = range};
    History history(32);
    history.NextFrame();
    const auto first = history.Prepare(draw);
    const auto duplicate = history.Prepare(draw);
    assert(first.store && !first.load && first.first_vertex == 100);
    assert(first.first_instance == 100 && first.instances == 2);
    assert(duplicate.store == first.store + 16); // shared geometry, different draw
    assert(history.Used() == 32); // firstInstance must NOT multiply the allocation
    assert(!history.Prepare(draw).store && history.stats.exhausted == 1);
    history.NextFrame();
    const auto next = history.Prepare(draw);
    assert(next.load == first.store && next.store != first.store);
    assert(history.Prepare(draw).load == duplicate.store);
    history.NextFrame(); // a missing frame invalidates the match
    history.NextFrame();
    assert(!history.Prepare(draw).load);

    // A changed index buffer may reference formerly unused holes inside the same min/max.
    // Do not accept that history merely because its addresses/counts stayed the same.
    history.NextFrame();
    auto changed = draw;
    changed.topology++;
    assert(!history.Prepare(changed).load);
    changed = draw;
    changed.first_instance++;
    assert(!history.Prepare(changed).load);
    history.NextFrame();
    changed = draw;
    changed.vertices.first++;
    assert(!history.Prepare(changed).load);

    History overflow(32);
    draw.vertices.first = 0;
    draw.vertices.count = INT32_MAX;
    draw.instances = UINT32_MAX;
    draw.first_instance = 0;
    assert(!overflow.Prepare(draw).store);
    assert(overflow.stats.exhausted == 1);
    draw.first_instance = 10;
    assert(!overflow.Prepare(draw).store && overflow.stats.invalid == 1);
    draw.first_instance = 0;
    draw.vertices.first = INT32_MAX;
    draw.vertices.count = 2;
    assert(!overflow.Prepare(draw).store && overflow.stats.invalid == 2);

    // Small skeletons: history only while the bone palette changes (weapon spinning).
    History gated(1024);
    const History::GateKey weapon{.shader = 7, .index_count = 3, .instances = 1};
    const auto frame = [&](uint64_t palette) {
        gated.NextFrame();
        return gated.Moving(weapon, palette);
    };
    assert(!gated.Moving(weapon, 1) && gated.stats.still == 1); // first sight
    assert(!frame(1));                    // same bones: camera motion
    assert(frame(2) && frame(3));         // spinning
    assert(!frame(3));                    // stopped
    gated.NextFrame();
    gated.NextFrame();
    assert(!gated.Moving(weapon, 4));     // after a skipped frame: no comparison
    assert(!gated.Moving(weapon, 5));     // second occurrence of the same draw
    assert(ClassifyBuffer(864) == BufferRole::Other && ClassifyBuffer(416) == BufferRole::Other);
    assert(ClassifyBuffer(96) == BufferRole::SmallSkeleton &&
           ClassifyBuffer(384) == BufferRole::SmallSkeleton);
    assert(ClassifyBuffer(656) == BufferRole::Skeleton && ClassifyBuffer(64) == BufferRole::Other);

    // Index ranges: reused between full scans, rescanned every Revalidate frames, trimmed.
    IndexRangeCache ranges;
    uint32_t scans = 0;
    const IndexRangeCache::Key mesh{.address = 0x1000, .count = 3, .index_size = 2};
    const auto scan = [&] {
        ++scans;
        return IndexRangeCache::Result{{4, 3}, 99};
    };
    assert(ranges.Get(mesh, 0, scan).topology == 99 && scans == 1);
    assert(ranges.Get(mesh, IndexRangeCache::Revalidate - 1, scan).range == (VertexRange{4, 3}));
    assert(scans == 1);
    ranges.Get(mesh, IndexRangeCache::Revalidate, scan);
    assert(scans == 2);
    ranges.Trim(IndexRangeCache::Revalidate + IndexRangeCache::Unused + 1);
    assert(ranges.Size() == 0);
    CheckStaggeredIndexRanges();
    CheckIndexRangeSwitches();

    assert(JitterPhases(1920, 1920) == 8);
    assert(JitterPhases(1280, 1920) == 18);
    assert(JitterPhases(960, 1920) == 32);
    assert(JitterPhases(640, 1920) == 72);
    assert(JitterPhases(0, 1920) == 8);
    std::puts("Motion history: PASS (ranges, restart, offsets, matching, capacity, gating, index cache, jitter)");
}
