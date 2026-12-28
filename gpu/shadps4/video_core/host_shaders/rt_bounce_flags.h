// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the per-frame flags RtBounce passes to rt_bounce.comp (Frame::flags). C++ and GLSL
// share this list, so both sides use the same names. A flag's value is its bit position; add
// new flags at the end.
#ifdef __cplusplus
#pragma once
#include "common/types.h"
namespace Vulkan {
#define RT_FLAG(name, bit) constexpr u32 name = 1u << (bit);
#else
#define RT_FLAG(name, bit) const uint name = 1u << (bit);
#endif

// Bounced light at half rate (docs/RT_SHADOWS.md, "Bounced light at half rate"): each frame
// traces the bounce on one checkerboard half of the pixels, at twice the weight.
RT_FLAG(FlagHalfBounce, 0)
RT_FLAG(FlagSky, 1)        // escaping rays bring the sky's light (Options::sky)
RT_FLAG(FlagSun, 2)        // the sun lights hits, with a shadow ray toward it
RT_FLAG(FlagScreen, 3)     // last frame's picture supplies the light at on-screen hits
// Lamps seen in reflections (docs/RT_SHADOWS.md, "Lamps seen in reflections"): reflection rays
// on wet ground and water show the fires of sprite lights, and the specular highlight leaves
// that share out so it is not counted twice.
RT_FLAG(FlagLampsSeen, 4)
RT_FLAG(FlagCache, 5)      // the radiance cache is bound: hits read it, misses feed it
// RT reflections.
RT_FLAG(FlagReflectOnly, 6)   // debug: show the reflections alone
RT_FLAG(FlagReflectScreen, 7) // last frame's picture is valid for reflection hits
RT_FLAG(FlagSkyMap, 8)        // reflections read the sky from the sky map, by direction
RT_FLAG(FlagShowGlass, 9)     // debug: tint what the reflections treat as glass
RT_FLAG(FlagSeeThrough, 10)   // see-through panes: the glass is not drawn but reflected over
                              // what lies behind (docs/RT_SHADOWS.md, "See-through glass")
RT_FLAG(FlagSharp, 11)        // glass and mirrors: one exact full-resolution ray per pixel
RT_FLAG(FlagGiSkyMap, 12)     // GI reads the sky by direction (Options::sky_by_direction)
RT_FLAG(FlagTextures, 13)     // albedo textures at hits (docs/RT_SHADOWS.md, "Textures at ray
                              // hits"); dynamic_surface holds the characters' table rows
RT_FLAG(FlagAlphaTest, 14)    // alpha-test ray hits (leaves, grass, hair)
RT_FLAG(FlagLeafThrough, 15)  // light passes through leaves (leaf_through.x > 0)
RT_FLAG(FlagPathSpec, 16)     // path-traced highlights replace the game's sun and lamp specular
// No new radiance cache entries while a load's fade-in settles; lookups still work.
RT_FLAG(FlagCacheHold, 17)
// The picture from before the transparent effects is bound (REFLECT_FINAL's binding 32).
// Subtracting it from last frame's picture leaves the fires as drawn (FireDrawn).
RT_FLAG(FlagEffectsKnown, 18)
// Physical materials (docs/RT_SHADOWS.md, "Physical materials"): GGX lobes and full Fresnel
// at grazing angles instead of the game's Phong lobes and damped Fresnel.
RT_FLAG(FlagPhysical, 19)
// The shader writes progress markers when hang diagnostics are enabled.
RT_FLAG(FlagHangProbe, 20)
// Path-traced water (docs/RT_SHADOWS.md, "Water"). FlagWater: meshes marked Water reflect and
// refract. FlagWet: glossy ground facing up gets a sharp GGX-sampled reflection ray per pixel.
RT_FLAG(FlagWater, 21)
RT_FLAG(FlagWet, 22)
// BB_RT_LEAF_CHAIN=1: a path through a leaf continues with the far side's direct light and
// further bounces instead of ending at the radiance cache.
RT_FLAG(FlagLeafChain, 23)
// Close bounces (docs/RT_SHADOWS.md, "Close bounces"): a hit within one radiance cache patch
// of the path's start is lit directly with shadow rays and takes only the bounced share from
// the cache.
RT_FLAG(FlagCloseHits, 24)
// Hidden layers (docs/RT_SHADOWS.md, "Black street patches: hidden layers"): rays pass
// through a layer the game culls just above the surface they leave.
RT_FLAG(FlagHiddenLayers, 25)
// Characters block a lamp's core too when they face it (LampCoreBlocked). Off: characters
// never block inside the core.
RT_FLAG(FlagCoreCharacters, 26)
// Lamp lists (LampsNear; docs/RT_SHADOWS.md, "Lamp lists"). Off (a debug comparison in the
// menu): the lamp loops visit every slot.
RT_FLAG(FlagLampLists, 27)
// Close hits listed (docs/RT_SHADOWS.md, "Close bounces"): TRACE PATH queues a path's close
// first hit and PATH_CLOSE lights the queued paths, instead of lighting each in place.
RT_FLAG(FlagCloseQueue, 28)
// Tinted windows (docs/RT_SHADOWS.md, "Tinted windows"): the area has meshes marked Tinted
// window, so REFLECT looks for them with one short ray per cell and raises their gloss for a
// glass-like reflection. Light through the windows needs only the mark, not this flag.
RT_FLAG(FlagWindows, 29)
// BB_RT_WET_LIT=1 (comparison): hits of the wet-ground ray are lit every frame with a shadow
// ray instead of the cache's smoothed light (docs/RT_SHADOWS.md, "Puddles: the wet-ground
// gloss gate").
RT_FLAG(FlagWetLitHits, 30)
// BB_RT_PATH_NOISE=1: TRACE PATH measures the noise of the raw light (StatsNoise;
// docs/RT_SHADOWS.md, "Where the grain comes from").
RT_FLAG(FlagPathNoise, 31)

// Frame.test carries the cost comparisons and the ray origin options.
RT_FLAG(PathTestNoBounce, 0)   // no bounced light
RT_FLAG(PathTestNoDirect, 1)   // no direct light (lamps, moon), on both sides of a leaf
RT_FLAG(PathTestNoLeafBack, 2) // no direct light on a leaf's back side
RT_FLAG(PathTestHalfLayout, 3) // the half-rate 16 x 8 layout with every pixel traced
RT_FLAG(PathTestNoMoonRay, 4)   // the moon's light without its shadow ray
RT_FLAG(PathTestRejectSelfFloor, 5) // Debug: skip the visible triangle in the floor test
RT_FLAG(PathPreciseOrigins, 6) // start the first diffuse ray on its visible triangle
RT_FLAG(PathTestReflectOrigins, 7) // start rough reflection rays on the visible triangle
RT_FLAG(PathTestR2, 8) // spread first-bounce directions across frames
#if defined(MANUAL_STATIC_FOLIAGE) || (defined(__cplusplus) && !defined(BB_PT_PUBLIC))
RT_FLAG(PathManualStaticFoliage, 9) // classify static foliage by mesh marks
#endif
#if defined(COMBINED_LAMP_CORE) || (defined(__cplusplus) && !defined(BB_PT_PUBLIC))
RT_FLAG(PathCombinedLampCore, 10) // trace static and character lamp blockers together
#endif

#if defined(REFLECTION_TESTS) || (defined(__cplusplus) && !defined(BB_PT_PUBLIC))
RT_FLAG(PathMarkedGlassOnly, 12)  // classify only marked glass and use projected coverage
RT_FLAG(PathSelectiveOrigins, 13) // keep the ordinary bias on smooth interiors
RT_FLAG(PathNoGlassPanes, 14)     // the current TLAS has no instance with the glass mask
#endif

#undef RT_FLAG
#ifdef __cplusplus
} // namespace Vulkan
#endif
