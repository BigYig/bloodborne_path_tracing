# Path tracing renderer

The Vulkan renderer collects scene geometry and lights from the game's draws.
Path tracing writes lighting into the game's targets before the game combines
diffuse light with surface color. Switching PT off leaves the game's lighting in use.

## Geometry and materials

The [rasterizer](../gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp)
identifies the relevant draws. The shader recompiler generates capture variants
that provide vertex positions and material inputs. The
[geometry cache](../gpu/shadps4/video_core/renderer_vulkan/rt_geometry_cache.cpp)
keeps static placements in world space. [RtAccel](../gpu/shadps4/video_core/renderer_vulkan/rt_accel.cpp)
builds acceleration structures and updates moving geometry for ray queries.

Texture samples determine surface color at ray hits. Alpha testing lets rays pass
through cutouts such as leaves. Mesh marks can override a material, identify a glass
pane or mirror, or hide geometry from both the picture and traced rays.

## Lighting and reflections

[RtBounce](../gpu/shadps4/video_core/renderer_vulkan/rt_bounce.cpp) prepares
resources and schedules the [lighting shaders](../gpu/shadps4/video_core/host_shaders/rt_bounce.comp).
The passes combine direct lighting from lamps and the sun with bounced light.
Surface roughness affects reflection sampling. Temporal filtering reuses compatible
samples to reduce flicker. The host and shader must agree on buffer layouts and
[feature flags](../gpu/shadps4/video_core/host_shaders/rt_bounce_flags.h).

Water uses reflection and refraction. Volumetric fog uses a lighting grid to
integrate scattering through the scene. Both depend on the reflections path.
To check the water fallback, leave reflections and volumetric fog enabled and
toggle PT Water. Look for visible fog in both cases and for the return of traced
water when re-enabled. Some water surfaces require a restart.

## Per-area settings

The developer preset includes the World Editor. The public preset reads the same
four files beside the active configuration. Their headers document the record formats.

| File | Contents |
| --- | --- |
| [rt_areas.txt](../rt_areas.txt) | Area defaults, sun, sky, fog and placed lights |
| [rt_lamp_marks.txt](../rt_lamp_marks.txt) | Changes to individual game lamps |
| [rt_mesh_marks.txt](../rt_mesh_marks.txt) | Material and visibility overrides for meshes and placements |
| [rt_sprite_marks.txt](../rt_sprite_marks.txt) | Texture rules for lights, mist and effect visibility |

Area 0 supplies defaults. For example, map `m24_01` uses section `[area 2401]`.
Back up edited files before replacing the defaults. See [PT settings](PATH_TRACING.md)
for quality presets and [build instructions](../packaging/windows/README.md) for the two builds.

### Circular particles

The World Editor lists the 64 x 64 circular particle under **Effect textures**.
The Windows player reads its saved mark from `rt_sprite_marks.txt`. **Mist hint**
uses the visible particles' heights to place ground mist. **Hide** and **Show**
change visibility independently. The effect does not provide individual positions
for wind measurement, light sources or bursts.
