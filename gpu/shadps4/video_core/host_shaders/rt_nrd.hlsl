// SPDX-License-Identifier: GPL-2.0-or-later
#include "NRD.hlsli"

#if NRD_NORMAL_ENCODING != 2 || NRD_ROUGHNESS_ENCODING != 1
#error NRD guide encoding must match the packed normal image and the SDK.
#endif

[[vk::binding(0, 0)]] ByteAddressBuffer frameData;
[[vk::binding(1, 0)]] Texture2D<float> depthTex;
[[vk::binding(2, 0)]] Texture2D<float4> normalTex;
[[vk::binding(4, 0)]] ByteAddressBuffer guides;

struct Constants
{
    uint flags;
};
[[vk::push_constant]] ConstantBuffer<Constants> constants;

// Byte offsets in the std430 FrameData prefix shared with rt_bounce.comp.
static const uint InvView = 0;
static const uint Projection = 96;
static const uint PrevView = 112;
static const uint PrevProjection = 160;
static const uint SceneSize = 176;
static const uint Jitter = 184;
static const uint FrameIndex = 240;

static const uint ObjectMotionValid = 1;
static const uint HalfBounce = 2;

static const uint GuideMiss = 0xfffffffe;
static const uint GuideHole = 0xfffffffb;
static const float DenoisingRange = 10000.0;
static const float InvalidViewZ = 1000000.0;
static const float3 HitDistanceParams = float3(3.0, 0.1, 20.0);

struct Surface
{
    float depth;
    float3 view;
    float3 worldNormal;
};

float4 Frame4(uint offset)
{
    return asfloat(frameData.Load4(offset));
}

float3 ViewPosition(float2 sceneUv, float depth, float4 projection)
{
    float2 ndc = sceneUv * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float z = projection.w / min(depth - projection.z, -1e-8);
    return float3(ndc * z / projection.xy, z);
}

float3 AdjacentViewPosition(int2 pixel, int2 size, float2 jitter, float4 projection)
{
    float depth = depthTex.Load(int3(clamp(pixel, int2(0, 0), size - 1), 0));
    return ViewPosition((float2(pixel) + 0.5) / size - jitter / size, depth, projection);
}

bool LoadSurface(int2 pixel, int2 size, out Surface surface)
{
    surface = (Surface)0;
    surface.depth = depthTex.Load(int3(pixel, 0));
    if (!isfinite(surface.depth) || surface.depth < 0.0 || surface.depth >= 1.0)
        return false;

    float4 projection = Frame4(Projection);
    float2 jitter = asfloat(frameData.Load2(Jitter));
    float2 sceneUv = (float2(pixel) + 0.5) / size - jitter / size;
    surface.view = ViewPosition(sceneUv, surface.depth, projection);
    if (!all(isfinite(surface.view)) || abs(surface.view.z) >= DenoisingRange ||
        abs(surface.view.z) <= 1e-4)
        return false;

    float3 normal = normalTex.Load(int3(pixel, 0)).xyz * 2.0 - 1.0;
    if (!all(isfinite(normal)) || dot(normal, normal) <= 0.01)
        return false;

    normal = normalize(normal);
    float3x3 invView = float3x3(Frame4(InvView).xyz, Frame4(InvView + 16).xyz,
                               Frame4(InvView + 32).xyz);
    float3 towardCamera = normalize(-mul(invView, surface.view));
    if (dot(normal, towardCamera) < -0.1)
    {
        // Match the trace's back-face normal correction on two-sided surfaces.
        float3 left = AdjacentViewPosition(pixel + int2(-1, 0), size, jitter, projection);
        float3 right = AdjacentViewPosition(pixel + int2(1, 0), size, jitter, projection);
        float3 up = AdjacentViewPosition(pixel + int2(0, -1), size, jitter, projection);
        float3 down = AdjacentViewPosition(pixel + int2(0, 1), size, jitter, projection);
        float3 dx = abs(right.z - surface.view.z) < abs(surface.view.z - left.z)
                        ? right - surface.view : surface.view - left;
        float3 dy = abs(down.z - surface.view.z) < abs(surface.view.z - up.z)
                        ? down - surface.view : surface.view - up;
        float3 ng = mul(invView, cross(dy, dx));
        ng = dot(ng, ng) > 0.0 ? normalize(ng) : towardCamera;
        ng = dot(ng, towardCamera) < 0.0 ? -ng : ng;
        if (dot(normal, ng) < -0.2)
            normal = -normal;
    }

    surface.worldNormal = normal;
    return true;
}

bool HasSample(uint hitWord)
{
    float distance = asfloat(hitWord);
    return hitWord == GuideMiss || (isfinite(distance) && distance >= 0.0);
}

bool GuideSupported(uint hitWord, bool halfBounce)
{
    return HasSample(hitWord) || (halfBounce && hitWord == GuideHole);
}

#if defined(NRD_SPEC_PREPARE) || defined(NRD_SPEC_RESOLVE)
uint SpecGuideOffset(int2 cell, int2 grid)
{
    // Preserve the leading RR hit-distance array. Each cell owns five floats after it.
    uint count = uint(grid.x * grid.y);
    uint index = uint(cell.y * grid.x + cell.x);
    return (count + 5 * index) * 4;
}
#endif

#if defined(NRD_PREPARE) || defined(NRD_SPEC_PREPARE)

[[vk::binding(3, 0)]] Texture2D<float4> objectTex;
[[vk::binding(5, 0)]] ByteAddressBuffer pathRaw;
[[vk::binding(6, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> inMotion;
[[vk::binding(7, 0)]] [[vk::image_format("rgb10a2")]] RWTexture2D<float4> inNormalRoughness;
[[vk::binding(8, 0)]] [[vk::image_format("r32f")]] RWTexture2D<float> inViewZ;
[[vk::binding(9, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> inSh0;
[[vk::binding(10, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> inSh1;

float3 DecodeDirection(uint packed)
{
    int2 signedWords = int2(int(packed << 16) >> 16, int(packed) >> 16);
    float2 e = max(float2(signedWords) / 32767.0, -1.0);
    float3 direction = float3(e, 1.0 - abs(e.x) - abs(e.y));
    if (direction.z < 0.0)
        direction.xy = (1.0 - abs(e.yx)) * float2(e.x < 0.0 ? -1.0 : 1.0,
                                                   e.y < 0.0 ? -1.0 : 1.0);
    return normalize(direction);
}

float2 Motion(int2 pixel, int2 size, Surface surface)
{
    if ((constants.flags & ObjectMotionValid) != 0)
    {
        float4 objectMotion = objectTex.Load(int3(pixel, 0));
        float depthThreshold = max(2e-7, (Frame4(Projection).z - surface.depth) * 0.01);
        if (objectMotion.z > 0.99 && abs(objectMotion.w - surface.depth) < depthThreshold &&
            all(isfinite(objectMotion.xy)) && all(abs(objectMotion.xy) <= 65504.0))
            return objectMotion.xy;
    }

    float4 view = float4(surface.view, 1.0);
    float4 world = float4(dot(Frame4(InvView), view), dot(Frame4(InvView + 16), view),
                          dot(Frame4(InvView + 32), view), 1.0);
    float3 prev = float3(dot(Frame4(PrevView), world), dot(Frame4(PrevView + 16), world),
                         dot(Frame4(PrevView + 32), world));
    float4 prevProjection = Frame4(PrevProjection);
    // A point behind the previous camera has no valid history. Send it offscreen.
    if (!all(isfinite(prev)) || prev.z * -sign(prevProjection.w) <= 1e-4)
        return 2.0 * float2(size);

    float2 prevNdc = prev.xy * prevProjection.xy / prev.z;
    float2 prevUv = prevNdc * float2(0.5, -0.5) + 0.5;
    float2 jitter = asfloat(frameData.Load2(Jitter));
    float2 motion = prevUv * size - (float2(pixel) + 0.5 - jitter);
    return all(isfinite(motion)) ? clamp(motion, -2.0 * size, 2.0 * size) : 2.0 * size;
}

#if defined(NRD_PREPARE)
[numthreads(8, 8, 1)]
void main(uint3 dispatchThread : SV_DispatchThreadID)
{
    int2 pixel = int2(dispatchThread.xy);
    int2 size = int2(asfloat(frameData.Load2(SceneSize)));
    if (any(pixel >= size))
        return;

    uint index = uint(pixel.y * size.x + pixel.x);
    uint2 guide = guides.Load2(index * 8);
    bool halfBounce = (constants.flags & HalfBounce) != 0;
    Surface surface;
    bool supported = GuideSupported(guide.y, halfBounce) && LoadSurface(pixel, size, surface);
    if (supported)
    {
        inMotion[pixel] = float4(Motion(pixel, size, surface), 0.0, 0.0);
        inNormalRoughness[pixel] = NRD_FrontEnd_PackNormalAndRoughness(surface.worldNormal, 1.0, 0.0);
        inViewZ[pixel] = abs(surface.view.z);
    }
    else
    {
        inMotion[pixel] = 0.0;
        inNormalRoughness[pixel] = NRD_FrontEnd_PackNormalAndRoughness(float3(0, 0, 1), 1.0, 0.0);
        inViewZ[pixel] = InvalidViewZ;
    }

    // NRD BLACK checkerboard packs only the traced half into the left side of each SH image.
    // At odd widths the last pixel owns its pair even on frames with no sample for it.
    bool sampledParity = !halfBounce || ((uint(pixel.x ^ pixel.y) ^ frameData.Load(FrameIndex)) & 1) == 0;
    bool unpairedEdge = pixel.x == size.x - 1 && (size.x & 1) != 0;
    if (!sampledParity && !unpairedEdge)
        return;

    int2 shPixel = int2(pixel.x >> (halfBounce ? 1 : 0), pixel.y);
    float4 sh0 = 0.0;
    float4 sh1 = 0.0;
    if (sampledParity && supported && HasSample(guide.y))
    {
        uint2 raw = pathRaw.Load2(index * 16 + 4);
        float3 radiance = f16tof32(uint3(raw.y & 0xffff, raw.y >> 16, raw.x >> 16));
        // The regular composite weights its checkerboard samples by two for the missing pixels.
        if (halfBounce)
            radiance *= 0.5;
        float viewZ = abs(surface.view.z);
        // A miss samples the distant environment. The compressed distance approaches two.
        float compressedHit = guide.y == GuideMiss ? 2.0 :
            REBLUR_FrontEnd_CompressHitDist(asfloat(guide.y), viewZ, HitDistanceParams, 1.0);
        sh0 = REBLUR_FrontEnd_PackSh(radiance, compressedHit, DecodeDirection(guide.x), sh1, true);
    }
    inSh0[shPixel] = sh0;
    inSh1[shPixel] = sh1;
}

#else
[numthreads(8, 8, 1)]
void main(uint3 dispatchThread : SV_DispatchThreadID)
{
    int2 cell = int2(dispatchThread.xy);
    int2 size = int2(asfloat(frameData.Load2(SceneSize)));
    int2 grid = (size + 1) / 2;
    if (any(cell >= grid))
        return;

    int2 pixel = cell * 2;
    uint guideOffset = SpecGuideOffset(cell, grid);
    float2 hitRoughness = asfloat(guides.Load2(guideOffset));
    float3 direction = asfloat(guides.Load3(guideOffset + 8));
    uint4 raw = pathRaw.Load4(uint(cell.y * grid.x + cell.x) * 16);
    float3 radiance = f16tof32(uint3(raw.x & 0xffff, raw.x >> 16, raw.y & 0xffff));

    Surface surface = (Surface)0;
    surface.depth = depthTex.Load(int3(pixel, 0));
    float2 jitter = asfloat(frameData.Load2(Jitter));
    float2 sceneUv = (float2(pixel) + 0.5 - jitter) / size;
    surface.view = ViewPosition(sceneUv, surface.depth, Frame4(Projection));
    surface.worldNormal = DecodeDirection(raw.w);
    float viewZ = abs(surface.view.z);
    bool supported = isfinite(surface.depth) && surface.depth >= 0.0 && surface.depth < 1.0 &&
                     all(isfinite(surface.view)) && viewZ > 1e-4 && viewZ < DenoisingRange &&
                     all(isfinite(hitRoughness)) && hitRoughness.x > 0.0 &&
                     all(isfinite(direction)) && all(isfinite(radiance));
    if (!supported)
    {
        inMotion[cell] = 0.0;
        inNormalRoughness[cell] = NRD_FrontEnd_PackNormalAndRoughness(float3(0, 0, 1), 1.0, 0.0);
        inViewZ[cell] = InvalidViewZ;
        inSh0[cell] = 0.0;
        inSh1[cell] = 0.0;
        return;
    }

    float roughness = saturate(hitRoughness.y);
    float compressedHit = hitRoughness.x == NRD_FP16_MAX ? 2.0 :
        REBLUR_FrontEnd_CompressHitDist(hitRoughness.x, viewZ, HitDistanceParams, roughness);
    // Motion is in scene pixels. The SDK packs the weighted mean direction without normalizing it.
    inMotion[cell] = float4(0.5 * Motion(pixel, size, surface), 0.0, 0.0);
    inNormalRoughness[cell] = NRD_FrontEnd_PackNormalAndRoughness(surface.worldNormal, roughness, 0.0);
    inViewZ[cell] = viewZ;
    float4 sh1;
    inSh0[cell] = REBLUR_FrontEnd_PackSh(radiance, compressedHit, direction, sh1, true);
    inSh1[cell] = sh1;
}
#endif

#elif defined(NRD_RESOLVE) || defined(NRD_SPEC_RESOLVE)

[[vk::binding(11, 0)]] Texture2D<float4> outSh0;
[[vk::binding(12, 0)]] Texture2D<float4> outSh1;
[[vk::binding(13, 0)]] RWByteAddressBuffer pathFilter;
[[vk::binding(14, 0)]] Texture2D<float4> preparedNormalRoughness;
[[vk::binding(15, 0)]] Texture2D<float> preparedViewZ;

float3 PreparedNormal(int2 pixel)
{
    return NRD_FrontEnd_UnpackNormalAndRoughness(preparedNormalRoughness.Load(int3(pixel, 0))).xyz;
}

float ReJitter(NRD_SG sh, float3 towardCamera, float roughness, int2 pixel, int2 size, uint lobe)
{
    if (any(pixel <= 0) || any(pixel >= size - 1))
        return 1.0;

    int2 east = pixel + int2(1, 0);
    int2 west = pixel - int2(1, 0);
    int2 north = pixel + int2(0, 1);
    int2 south = pixel - int2(0, 1);
    float viewZ = preparedViewZ.Load(int3(pixel, 0));
    float4 neighbors = float4(preparedViewZ.Load(int3(east, 0)), preparedViewZ.Load(int3(west, 0)),
                             preparedViewZ.Load(int3(north, 0)), preparedViewZ.Load(int3(south, 0)));
    // Prepare marks unsupported surfaces out of range. Let the SDK reject discontinuities
    // between the remaining valid surfaces.
    if (!all(isfinite(neighbors)) || any(neighbors <= 1e-4) || any(neighbors >= DenoisingRange))
        return 1.0;

    // Decode the center from the same format as its neighbors so flat normals match.
    // The SDK evaluates both lobes. Each pass only reads its own component.
    return NRD_SG_ReJitter(sh, sh, towardCamera, roughness,
                           viewZ, neighbors.x, neighbors.y, neighbors.z, neighbors.w,
                           PreparedNormal(pixel), PreparedNormal(east), PreparedNormal(west),
                           PreparedNormal(north), PreparedNormal(south))[lobe];
}

#if defined(NRD_RESOLVE)
static const uint DirectionalDetail = 4;

bool ResolveDirectionalDetail(NRD_SG sh, Surface surface, int2 pixel, int2 size,
                              out float3 radiance)
{
    radiance = 0.0;
    float3x3 invView = float3x3(Frame4(InvView).xyz, Frame4(InvView + 16).xyz,
                               Frame4(InvView + 32).xyz);
    float3 toCamera = -mul(invView, surface.view);
    float cameraLengthSquared = dot(toCamera, toCamera);
    if (dot(sh.c1, sh.c1) <= 1e-12 || !isfinite(cameraLengthSquared) || cameraLengthSquared <= 1e-12)
        return false;

    float3 towardCamera = toCamera * rsqrt(cameraLengthSquared);
    // The prepare pass packs a diffuse roughness of one.
    const float roughness = 1.0;
    radiance = NRD_SG_ResolveDiffuse(sh, surface.worldNormal, towardCamera, roughness) *
               ReJitter(sh, towardCamera, roughness, pixel, size, 0);
    return all(isfinite(radiance));
}

[numthreads(8, 8, 1)]
void main(uint3 dispatchThread : SV_DispatchThreadID)
{
    int2 pixel = int2(dispatchThread.xy);
    int2 size = int2(asfloat(frameData.Load2(SceneSize)));
    if (any(pixel >= size))
        return;

    uint index = uint(pixel.y * size.x + pixel.x);
    Surface surface;
    bool halfBounce = (constants.flags & HalfBounce) != 0;
    if (!GuideSupported(guides.Load(index * 8 + 4), halfBounce) || !LoadSurface(pixel, size, surface))
        return;

    float4 sh0 = outSh0.Load(int3(pixel, 0));
    float3 sh1 = outSh1.Load(int3(pixel, 0)).xyz;
    if (!all(isfinite(sh0)) || !all(isfinite(sh1)))
        return;

    NRD_SG sh = REBLUR_BackEnd_UnpackSh(sh0, sh1);
    float3 radiance;
    bool resolved = false;
    if ((constants.flags & DirectionalDetail) != 0)
        resolved = ResolveDirectionalDetail(sh, surface, pixel, size, radiance);
    if (!resolved)
    {
        // The raw path is already cosine-sampled. With the SDK's first-order resolve, the
        // average of 1/3 + dot(N, L) for a cosine hemisphere is one.
        radiance = NRD_SH_ResolveDiffuse(sh, surface.worldNormal);
    }
    if (!all(isfinite(radiance)))
        return;

    uint3 rgb = f32tof16(clamp(radiance, 0.0, NRD_FP16_MAX));
    uint address = index * 16 + 8;
    uint frames = pathFilter.Load(address + 4) & 0xffff0000;
    pathFilter.Store2(address, uint2(rgb.x | (rgb.y << 16), frames | rgb.z));
}

#else
float4 ResolveSpecular(int2 cell, int2 size)
{
    float viewZ = preparedViewZ.Load(int3(cell, 0));
    if (!isfinite(viewZ) || viewZ <= 1e-4 || viewZ >= DenoisingRange)
        return 0.0;

    float4 sh0 = outSh0.Load(int3(cell, 0));
    float3 sh1 = outSh1.Load(int3(cell, 0)).xyz;
    if (!all(isfinite(sh0)) || !all(isfinite(sh1)) || sh0.x < 0.0)
        return 0.0;

    NRD_SG sh = REBLUR_BackEnd_UnpackSh(sh0, sh1);
    float3 radiance = 0.0;
    if (sh.c0 > 0.0)
    {
        float4 normalRoughness = NRD_FrontEnd_UnpackNormalAndRoughness(
            preparedNormalRoughness.Load(int3(cell, 0)));
        float4 projection = Frame4(Projection);
        float2 jitter = asfloat(frameData.Load2(Jitter));
        float2 sceneUv = (float2(cell * 2) + 0.5 - jitter) / size;
        float2 ndc = sceneUv * float2(2.0, -2.0) + float2(-1.0, 1.0);
        float3 viewRay = -sign(projection.w) * float3(ndc / projection.xy, 1.0);
        float3x3 invView = float3x3(Frame4(InvView).xyz, Frame4(InvView + 16).xyz,
                                   Frame4(InvView + 32).xyz);
        float3 toCamera = -mul(invView, viewRay);
        float cameraLengthSquared = dot(toCamera, toCamera);
        if (!all(isfinite(normalRoughness)) || !isfinite(cameraLengthSquared) ||
            cameraLengthSquared <= 1e-12)
            return 0.0;

        // The trace already normalizes the sampled lobe. Use its filtered color directly and
        // recover local normal detail with the specular ratio, avoiding a second geometry weight.
        radiance = NRD_SG_ExtractColor(sh);
        if (dot(sh.c1, sh.c1) > 1e-12)
            radiance *= ReJitter(sh, toCamera * rsqrt(cameraLengthSquared), normalRoughness.w,
                                  cell, (size + 1) / 2, 1);
    }
    return all(isfinite(radiance)) ? float4(clamp(radiance, 0.0, NRD_FP16_MAX), 1.0) : 0.0;
}

[numthreads(8, 8, 1)]
void main(uint3 dispatchThread : SV_DispatchThreadID)
{
    int2 cell = int2(dispatchThread.xy);
    int2 size = int2(asfloat(frameData.Load2(SceneSize)));
    int2 grid = (size + 1) / 2;
    if (any(cell >= grid))
        return;

    // Replace the guides with the resolved RGB and validity for every cell.
    pathFilter.Store4(SpecGuideOffset(cell, grid), asuint(ResolveSpecular(cell, size)));
}
#endif

#endif
