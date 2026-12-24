// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: path tracing's fixed values: tuned once and left. They are not in the menu or in
// bbport.ini; change them here.
#pragma once

namespace Vulkan::RtTuning {

// Lights.

/// The lamps' source radius (m): the softness of their shadows. The housing outside it
/// occludes, the source never.
inline constexpr float LampSize = 0.03f;

/// The game's lamps without their range (rt_bounce.comp LampFalloff): the inverse square law
/// in place of the game's radius. The sprite lights too, with RtBounce::SpriteNaturalRadius.
inline constexpr bool LampNatural = true;
/// A lamp the game ends with (1 - d/r)^2 keeps its brightness at the lamp and halves at
/// r x sqrt(LampNaturalFar / 12).
inline constexpr float LampNaturalFar = 0.5f;
/// A lamp's light is followed out to where it has fallen to this brightness.
inline constexpr float LampNaturalEnd = 0.007f;

/// The lamps' diffuse falloff by the game's light shader family (docs/RT_SHADOWS.md, "Lamp
/// falloff by family"; rt_bounce.comp LampFalloff). Family A's is (1 - d/r)^2, family B's
/// max(0, 1/d^2 - 1/r^2): far dimmer away from a big lamp.
///   0: A's for every lamp (the cutscenes' big effect lights come out far too bright)
///   1: B's for lamps only family B draws, A's for the rest
///   2: B's for every lamp family B draws
inline constexpr int LampFalloff = 1;

/// Each small group of pixels lists the lamps that can reach it and the lighting skips the
/// rest (rt_bounce.comp LampsNear). Off: every lamp is checked at every point (slower, the
/// same picture).
inline constexpr bool LampLists = true;

/// Lamps the game has not drawn yet shine from its own light list (RtGameLights).
inline constexpr bool LampUnseen = true;

/// The game often repeats a carried lamp's position for a frame, then catches up: such a
/// frame moves the lamp on by its last step.
inline constexpr bool LampFillRepeats = true;

/// Marked fires and glows shine (docs/RT_SHADOWS.md, "Sprite lights"). Off: the game's own
/// lamps shine in their place.
inline constexpr bool SpriteLights = true;

// Sky and bounced light.

/// Scales the light from the open sky (1: about the game's baked sky light on open ground). An
/// area's own sky brightness multiplies it.
inline constexpr float SkyLight = 1.5f;

/// Scales the sky's and the bounced light, not the direct light (1: physical).
inline constexpr float BounceStrength = 1.0f;
/// Scales the hits' albedo for the light they bounce, not for how they look (1-8, the result
/// at most 0.95). 1: physical; 3-5: light spreads much further into rooms.
inline constexpr float BounceAlbedoBoost = 1.0f;
/// Share of that boost's extra that keeps the hit's colour. 0: the extra is grey, so bounces
/// do not saturate; 1: the colour is boosted too.
inline constexpr float BounceColour = 0.0f;

/// Radiance cache (docs/RT_SHADOWS.md, "Radiance cache"): the bounce's rays end at their first
/// hit and take the light there from a world-space cache of surface patches.
inline constexpr bool RadianceCache = true;
/// Light from the picture (docs/RT_SHADOWS.md): a bounce ray that hits a surface the camera
/// saw last frame takes its light from the picture there.
inline constexpr bool LightFromPicture = true;
/// Textures at ray hits (docs/RT_SHADOWS.md): rays that hit something off screen take its
/// albedo from its texture. Off: plain grey.
inline constexpr bool HitTextures = true;

// Materials and water.

/// Path-traced highlights (docs/RT_SHADOWS.md, "Path-traced specular"): the moon's and lamps'
/// highlights, soft-shadowed by the path tracer's shadow rays, replace the game's specular
/// light; RT reflections add to them.
inline constexpr bool PathSpecular = true;
/// Physical materials (docs/RT_SHADOWS.md, "Physical materials"): GGX lobes, full grazing-angle
/// Fresnel, and the diffuse gives up what the Fresnel reflects. Off: the game's Phong lobes and
/// its gloss-damped Fresnel.
inline constexpr bool PhysicalMaterials = true;

/// The depth (m) over which light in water falls by a factor of e (0.05-10).
inline constexpr float WaterClarity = 1.0f;
/// The game's gloss from which upward-facing ground mirrors the scene per pixel (a puddle),
/// blending in from 0.1 below (0.5-1). The game's wet spots have gloss 0.91-0.98 and its
/// puddles fade out continuously, so lower means wider puddles.
inline constexpr float WetGloss = 0.60f;
/// Wet ground and water show a sprite light's fire as the game draws it, in place of the wide
/// highlight (docs/RT_SHADOWS.md, "Lamps seen in reflections"). Needs PathSpecular.
inline constexpr bool LampsSeen = true;

/// How readily the path-traced water surface reflects (0.25-8): the share it lets through is
/// raised to this power (rt_bounce.comp WaterReflectance). 1: as water does, a tenth from 25
/// degrees up; 2: about twice that.
inline constexpr float WaterReflectivity = 1.5f;
/// The light on a layer the game draws under its water (the Hunter's Nightmare's blood; 0-8).
/// 0: as the game draws it, unlit.
inline constexpr float WaterLayerLight = 1.0f;
/// Ray Reconstruction's guides at the water surface's pixels are the water's (its normal,
/// roughness and Fresnel; RtRrGuides::PatchWater). Off: the floor's under the water.
inline constexpr bool WaterRrGuides = true;

/// The game's mirror views for its water are path traced over (docs/RT_SHADOWS.md, "Path-traced
/// water reflections"). Used only while its water shader is not replaced
/// (RtBounce::WaterSurface()).
inline constexpr bool WaterMirror = true;
/// Those views are not drawn at all; the path-traced reflection fills their pictures
/// (docs/RT_SHADOWS.md, "The water's mirror view not drawn"). Needs WaterMirror.
inline constexpr bool WaterViewSkip = true;

// Material and post-processing.

/// Strengths used while the matching visual effects are enabled.
inline constexpr float MetalReflections = 0.50f;
inline constexpr float SharpMetal = 0.60f;
inline constexpr float Glare = 0.10f;
inline constexpr float LeafTransmission = 3.0f;

/// Thickness of a flat glass pane for the lateral shift of transmitted rays.
inline constexpr float GlassThicknessMetres = 0.004f;

/// Keep material response and particle brightness consistent across areas.
inline constexpr float GlassClarity = 0.70f;
inline constexpr float MirrorReflect = 0.70f;
inline constexpr float ParticleReference = 0.120f;
inline constexpr float SmokeBoost = 2.50f;

/// Sample sky light by direction and provide hit distance to Ray Reconstruction.
inline constexpr bool SkyByDirection = true;
inline constexpr bool RrHitDistance = true;

/// Scale sprite lights with source size. Replace game lights within this distance in metres.
inline constexpr float SpriteLightGrow = 1.0f;
inline constexpr float SpriteLightReplace = 1.75f;
inline constexpr float FireFlicker = 1.60f;

/// Give each fire a light the size of its flames. Only predict unseen fires at reliable spots.
inline constexpr bool SpriteLightVolume = true;
inline constexpr bool SpriteLightUnseen = true;
inline constexpr bool SpriteLightKeepDark = true;
inline constexpr bool SpriteLightStrict = true;

// Fog.

/// Use both shared fog and marked volumes, with marked sprites hidden as the volume runs.
inline constexpr unsigned FogSource = 2u;
inline constexpr bool FogShape = true;
inline constexpr bool FogHideSprites = true;
inline constexpr bool FogLevelHide = true;
inline constexpr float FogLevelCount = 1.0f;

/// Use the area density at the camera and blend to the distance density over metres.
inline constexpr float FogNearAmount = 1.0f;
inline constexpr float FogNearReach = 8.0f;

/// Keep full light history in moving fog, with density refilling over seconds.
inline constexpr bool FogLightHeld = true;
inline constexpr float FogFlowRefill = 15.0f;
inline constexpr float FogFlowGusts = 2.0f;

/// Moving bodies push the fog and can sweep away all of its density where they pass.
inline constexpr float FogFlow = 2.0f;
inline constexpr float FogFlowPart = 1.0f;
/// Scale how hard gunshots and marked sprite bursts push the fog sideways.
inline constexpr float FogFlowShots = 2.0f;
inline constexpr float FogFlowBursts = 1.0f;
inline constexpr bool FogPunchSideways = true;

/// Skip the game's screen-space shafts while path tracing is on.
inline constexpr bool HideSunShafts = true;
/// Scale the fog's optical depth for self-shadowing and limit the lamps shadowed per froxel.
inline constexpr float FogSelfShadow = 1.0f;
inline constexpr unsigned FogLampRays = 4;

/// Limit the samples gathered by a froxel, including near the camera.
inline constexpr unsigned FogSettle = 16;
inline constexpr unsigned FogSettleNear = 16;

/// Shortens density history where the wind moves fog or a fresh shot opens a hole.
inline constexpr int FogSettleMoving = 4;

/// The fog's ambient light comes from the air's own grid, fed by rays (rt_bounce.comp FOG_AIR;
/// docs/RT_SHADOWS.md, "The air's light"). Off: from the mist light volume.
inline constexpr bool FogAirLight = true;
/// Window lights reach the fog through beam maps (rt_bounce.comp FOG_BEAMS; docs/RT_SHADOWS.md,
/// "Beam maps"). Off: a ray per window, grainy at a high intensity.
inline constexpr bool FogBeamMaps = true;
/// The world's surfaces stop the wind as well as the flow. Off: the wind carries the fog
/// through walls. Needs FogFlow.
inline constexpr bool FogWallsStopWind = true;

// Scene.

/// The game's moving objects (doors, gates, lifts; RtMovableObjects reads them from the map
/// files) move in the trace: cached, but rebuilt from every frame the game draws them. Off:
/// cached like the walls around them, so only a re-capture notices a move.
inline constexpr bool MovableObjects = true;

} // namespace Vulkan::RtTuning
