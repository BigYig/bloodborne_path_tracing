// SPDX-License-Identifier: GPL-2.0-or-later

struct PreciseRayOrigin {
    vec3 position;
    vec3 normal;
    float bias;
    float depth_delta;
};

#ifdef REFLECTION_TESTS
bool OriginNeighbourOnPlane(vec3 delta, vec3 view_normal) {
    // Reject a missing or unbounded step before forming dot products with invalid coordinates.
    if (any(greaterThanEqual(floatBitsToUint(delta) & uvec3(0x7fffffffu), uvec3(0x7f800000u)))) {
        return false;
    }
    const float step_sq = dot(delta, delta);
    const float height = dot(delta, view_normal);
    return step_sq > 0.0 && !NonFinite(step_sq) && height * height <= 0.0004 * step_sq;
}

// Use the standard bias only inside well-sampled planes with a reliable launch normal.
bool StandardBiasForPlanarOrigin(float distance, vec3 to_camera, vec3 raster_normal,
                                 vec3 shading_normal, vec3 view_cross, vec3 left, vec3 right,
                                 vec3 up, vec3 down) {
    const float shade_sq = dot(shading_normal, shading_normal);
    const float area_sq = dot(view_cross, view_cross);
    if (!(distance >= 2.0 && raster_normal.y >= -0.7 &&
          dot(raster_normal, to_camera) >= 0.35 * distance &&
          shade_sq >= 0.25 && shade_sq <= 2.25 && area_sq > 1e-24 && !NonFinite(area_sq))) {
        return false;
    }
    const vec3 shade = shading_normal * inversesqrt(shade_sq);
    if (!(shade.y >= -0.7 && dot(raster_normal, shade) >= 0.98)) {
        return false;
    }
    const vec3 view_normal = view_cross * inversesqrt(area_sq);
    return OriginNeighbourOnPlane(left, view_normal) &&
           OriginNeighbourOnPlane(right, view_normal) &&
           OriginNeighbourOnPlane(up, view_normal) &&
           OriginNeighbourOnPlane(down, view_normal);
}
#endif

bool ReconstructRayOrigin(rayQueryEXT query, vec3 world, float distance, vec3 direction,
                          vec3 raster_normal, out PreciseRayOrigin origin) {
    const float depth_delta = rayQueryGetIntersectionTEXT(query, true) - distance;
    const float tolerance = clamp(0.001 + distance * distance * 0.000015, 0.002, 0.02);
    const vec2 bary = rayQueryGetIntersectionBarycentricsEXT(query, true);
    if (NonFinite(depth_delta) || abs(depth_delta) > tolerance ||
        NonFinite(vec3(bary, 0.0)) || min(min(bary.x, bary.y), 1.0 - bary.x - bary.y) <= 1e-5) {
        return false;
    }

    vec3 corners[3];
    rayQueryGetIntersectionTriangleVertexPositionsEXT(query, true, corners);
    const mat4x3 to_world = rayQueryGetIntersectionObjectToWorldEXT(query, true);
    const vec3 edge1 = corners[1] - corners[0], edge2 = corners[2] - corners[0];
    const mat3 basis = mat3(to_world[0], to_world[1], to_world[2]);
    vec3 face = cross(basis * edge1, basis * edge2);
    const float area = length(face);
    if (NonFinite(area) || area <= 1e-12) {
        return false;
    }
    face /= area;
    if (dot(face, direction) > 0.0) {
        face = -face;
    }
    if (!(dot(face, raster_normal) >= 0.9 && dot(face, direction) < -0.02)) {
        return false;
    }

    // Add the object anchor and world translation last to limit rounding at large coordinates.
    precise vec3 local = corners[0] + fma(vec3(bary.x), edge1, bary.y * edge2);
    precise vec3 point = to_world[3] +
                         fma(to_world[0], vec3(local.x),
                             fma(to_world[1], vec3(local.y), to_world[2] * local.z));

    // Project the triangle, transform and world-coordinate rounding scales onto the face.
    const vec3 extent = abs(corners[0]) + abs(edge1) + abs(edge2);
    const vec3 scale = abs(to_world[0]) * extent.x + abs(to_world[1]) * extent.y +
                       abs(to_world[2]) * extent.z + abs(to_world[3]) + abs(point);
    const float bias = max(1e-5, 4.76837158e-7 * dot(abs(face), scale));
    if (NonFinite(point) || NonFinite(scale) || !(bias <= 0.001) ||
        !(length((point - world) - depth_delta * direction) <= max(0.0005, 4.0 * bias))) {
        return false;
    }
    precise vec3 start = fma(vec3(bias), face, point);
    if (NonFinite(start) || !(dot(start - point, face) > 0.0)) {
        return false;
    }
    origin = PreciseRayOrigin(start, face, bias, depth_delta);
    return true;
}
