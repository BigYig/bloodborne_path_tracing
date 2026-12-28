// SPDX-License-Identifier: GPL-2.0-or-later
#undef NDEBUG
#include <array>
#include <cassert>
#include <cstdio>

#include "gpu/shadps4/video_core/renderer_vulkan/rt_opaque_layout.h"

using namespace Vulkan::Rt;

int main() {
    const OpaqueLayoutLimits limits{8, 40, 30, 8, 8};
    const OpaqueLayoutIdentity a{.shader = 1, .actor = 21};
    const OpaqueLayoutIdentity b{.shader = 2, .actor = 22};
    const OpaqueLayoutIdentity c{.shader = 3, .actor = 23};
    const std::array<uint32_t, 3> tri{0, 1, 3};
    const std::array<uint32_t, 6> pair{0, 1, 2, 0, 2, 3};
    const std::array<OpaqueLayoutSpan, 1> pose{{{3, 3}}};
    const std::array<OpaqueLayoutSpan, 1> other_pose{{{0, 3}}};
    // The untextured draw between two textured ones leaves a triangle gap in the table.
    const std::array ordered{
        OpaqueLayoutDraw{a, 4, pair, 0, pose}, OpaqueLayoutDraw{b, 4, tri, {}, {}},
        OpaqueLayoutDraw{c, 4, tri, 1, other_pose}};
    const std::array permuted{
        OpaqueLayoutDraw{c, 4, tri, 0, other_pose}, OpaqueLayoutDraw{a, 4, pair, 1, pose},
        OpaqueLayoutDraw{b, 4, tri, {}, {}}};
    const auto first = PlanOpaqueLayout(ordered, limits);
    const auto second = PlanOpaqueLayout(permuted, limits);
    assert(first && second);
    assert(first->indices == (std::vector<uint32_t>{0, 1, 2, 0, 2, 3, 4, 5, 7, 8, 9, 11}));
    assert(first->topology == second->topology);
    assert((second->draws[0].source_draw == 1 && second->draws[0].first_vertex == 0));
    assert((second->draws[2].source_draw == 0 && second->draws[2].first_vertex == 8));
    assert((second->materials[0].source_material == 1 &&
            second->materials[0].triangles == OpaqueLayoutSpan{0, 2}));
    assert((second->materials[1].source_material == 0 &&
            second->materials[1].triangles == OpaqueLayoutSpan{3, 1}));
    assert((second->measured_poses == std::vector<OpaqueLayoutSpan>{{9, 3}, {3, 3}}));
    assert(ExactOpaqueLayoutMatch(*second, *first, 11, 10, 1, 1));
    assert(!ExactOpaqueLayoutMatch(*second, *first, 12, 10, 1, 1));
    assert(!ExactOpaqueLayoutMatch(*second, *first, 11, 10, 2, 1));
    assert(!ExactOpaqueLayoutMatch(*second, {}, 11, 10, 1, 1));

    auto changed = ordered;
    auto replacement = b;
    replacement.actor = 31;
    changed[1].identity = replacement;
    const auto new_actor = PlanOpaqueLayout(changed, limits);
    assert(new_actor && new_actor->indices == first->indices);
    assert(!ExactOpaqueLayoutMatch(*new_actor, *first, 11, 10, 1, 1));
    changed = ordered;
    const std::array<uint32_t, 3> other_tri{0, 1, 2};
    changed[1].local_indices = other_tri;
    auto new_index = PlanOpaqueLayout(changed, limits);
    assert(new_index);
    new_index->topology = first->topology; // Even equal hash metadata cannot approve an update.
    assert(!ExactOpaqueLayoutMatch(*new_index, *first, 11, 10, 1, 1));
    changed[1].identity = a;
    assert(!PlanOpaqueLayout(changed, limits));
    changed[1].identity.reset();
    assert(!PlanOpaqueLayout(changed, limits));
    changed = ordered;
    changed[1].vertices = 3;
    assert(!PlanOpaqueLayout(changed, limits));
    changed = ordered;
    changed[2].material = 2;
    assert(!PlanOpaqueLayout(changed, limits));
    assert(!PlanOpaqueLayout(ordered, {8, 40, 30, 8, 1}));
    assert(!PlanOpaqueLayout({}, limits));
    std::puts("Opaque layout permutation, ownership, material, pose and history checks passed.");
}
