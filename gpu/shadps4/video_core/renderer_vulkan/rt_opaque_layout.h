// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace Vulkan::Rt {

// Offline plan. The caller must establish unique ownership without using animated placement.
struct OpaqueLayoutIdentity {
    uint64_t shader{}, geometry{}, index_source{}, index_topology{}, actor{};
    uint32_t index_count{}, instances{}, first_instance{};
    int32_t base_vertex{};
    auto operator<=>(const OpaqueLayoutIdentity&) const = default;
};

struct OpaqueLayoutSpan {
    uint32_t first{}, count{};
    bool operator==(const OpaqueLayoutSpan&) const = default;
};

struct OpaqueLayoutDraw {
    std::optional<OpaqueLayoutIdentity> identity;
    uint32_t vertices{};
    std::span<const uint32_t> local_indices;
    // The original compact material slot. The original program row referenced by that material
    // stays attached to it. Untextured draws have no slot.
    std::optional<uint32_t> material;
    std::span<const OpaqueLayoutSpan> measured_poses;
};

struct OpaqueLayoutLimits {
    uint32_t draws, vertices, indices, materials, poses;
};

struct OpaqueLayoutPlacement {
    OpaqueLayoutIdentity identity;
    size_t source_draw;
    uint32_t first_vertex, vertex_count, first_index, index_count;
};

struct OpaqueLayoutMaterial {
    uint32_t source_material;
    OpaqueLayoutSpan triangles;
};

struct OpaqueLayoutPlan {
    std::vector<OpaqueLayoutPlacement> draws;
    std::vector<uint32_t> indices;
    std::vector<OpaqueLayoutMaterial> materials;
    std::vector<OpaqueLayoutSpan> measured_poses;
    uint32_t vertex_count = 0;
    uint64_t topology = 0;
};

inline std::optional<OpaqueLayoutPlan> PlanOpaqueLayout(std::span<const OpaqueLayoutDraw> draws,
                                                       OpaqueLayoutLimits limits) {
    if (draws.empty() || draws.size() > limits.draws) {
        return std::nullopt;
    }
    uint32_t vertices = 0, indices = 0, materials = 0, poses = 0;
    std::vector<size_t> order;
    order.reserve(draws.size());
    for (size_t i = 0; i < draws.size(); ++i) {
        const auto& draw = draws[i];
        if (!draw.identity || !draw.vertices || draw.local_indices.size() < 3 ||
            draw.local_indices.size() % 3 || draw.vertices > limits.vertices - vertices ||
            draw.local_indices.size() > limits.indices - indices ||
            draw.measured_poses.size() > limits.poses - poses ||
            (draw.material && (*draw.material != materials || materials >= limits.materials))) {
            return std::nullopt;
        }
        for (const auto pose : draw.measured_poses) {
            if (!pose.count || pose.first > draw.local_indices.size() ||
                pose.count > draw.local_indices.size() - pose.first) {
                return std::nullopt;
            }
        }
        vertices += draw.vertices;
        indices += uint32_t(draw.local_indices.size());
        materials += draw.material.has_value();
        poses += uint32_t(draw.measured_poses.size());
        order.push_back(i);
    }
    std::ranges::sort(order, {}, [&](size_t i) { return *draws[i].identity; });

    OpaqueLayoutPlan plan;
    plan.draws.reserve(draws.size());
    plan.indices.reserve(indices);
    plan.materials.reserve(materials);
    plan.measured_poses.reserve(poses);
    std::vector<uint32_t> index_bases(draws.size());
    for (const size_t i : order) {
        const auto& draw = draws[i];
        if (!plan.draws.empty() && plan.draws.back().identity == *draw.identity) {
            return std::nullopt;
        }
        const auto first_index = uint32_t(plan.indices.size());
        const auto count = uint32_t(draw.local_indices.size());
        plan.draws.push_back({*draw.identity, i, plan.vertex_count, draw.vertices, first_index, count});
        index_bases[i] = first_index;
        if (draw.material) {
            plan.materials.push_back({*draw.material, {first_index / 3, count / 3}});
        }
        plan.topology ^= (uint64_t(count) << 32) | plan.vertex_count;
        for (uint32_t local : draw.local_indices) {
            if (local >= draw.vertices) {
                return std::nullopt;
            }
            const uint32_t rebased = plan.vertex_count + local;
            plan.indices.push_back(rebased);
            plan.topology = (plan.topology ^ rebased) * 0x100000001b3ull;
        }
        plan.vertex_count += draw.vertices;
    }
    // Preserve the original measurement order: held bounds may only have room for a prefix.
    for (size_t i = 0; i < draws.size(); ++i) {
        for (const auto pose : draws[i].measured_poses) {
            plan.measured_poses.push_back({index_bases[i] + pose.first, pose.count});
        }
    }
    return plan;
}

// This is an additional predicate for the existing refit guards. The previous plan must describe
// the recorded BLAS input for the same cache generation, not an attempted or partial capture.
inline bool ExactOpaqueLayoutMatch(const OpaqueLayoutPlan& now, const OpaqueLayoutPlan& previous,
                                   uint64_t frame, uint64_t previous_frame,
                                   uint64_t generation, uint64_t previous_generation) {
    if (generation != previous_generation || frame <= previous_frame ||
        frame - previous_frame != 1 || now.draws.empty() ||
        now.vertex_count != previous.vertex_count || now.indices != previous.indices) {
        return false;
    }
    return std::ranges::equal(now.draws, previous.draws, [](const auto& a, const auto& b) {
        return a.identity == b.identity && a.first_vertex == b.first_vertex &&
               a.vertex_count == b.vertex_count && a.first_index == b.first_index &&
               a.index_count == b.index_count;
    });
}

} // namespace Vulkan::Rt
