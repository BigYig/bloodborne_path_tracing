# Bloodborne Path Tracing v1.0.0

**Download `Bloodborne-Path-Tracing-v1.0.0-Windows.zip` to play.** It contains the launcher, the renderer and the lighting settings for each area. The game files are separate. You need your own decrypted retail copy of Bloodborne, with update **1.09** for the community frame-rate, resolution and effects patches.

Before downloading the player, review the graphics component terms in `COMPONENT_TERMS.md` and the source guide in `THIRD_PARTY.md` in the repository. The launcher asks you to accept the terms for the separately licensed graphics files on first use. The project source is available independently under its free software licenses.

## What to look for

Stand near a lamp in Central Yharnam and press **F10** to compare path tracing with the game's original lighting. Watch the light bounce from the street onto nearby walls, the shadows move under your character and the reflections break up across wet stone.

- **Lighting** supports up to four bounces. Individual areas have hand-tuned lamps, windows, materials and mist.
- **Reflections and water** respond to surface roughness. **PT Water** traces both reflections and refraction.
- **Volumetric fog** reveals shafts of light and shadows in the air. On **High** and **Ultra**, try walking or firing a gun through ground mist.
- **Foliage** lets light through gaps between leaves on **High** and **Ultra**.

## Before you start

Use 64-bit Windows 10 version 1903 or later, or Windows 11, with a Haswell or Ryzen CPU or newer. Path tracing needs a Vulkan 1.3 GPU with hardware ray tracing, ray queries, acceleration structures and ray tracing position fetch. Install a current graphics driver. The built-in denoiser works without DLSS. DLSS Ray Reconstruction is optional on supported GeForce RTX cards.

1. Back up your saves. Extract the entire Windows ZIP into a new writable folder, separate from any other installation. Keep all four `rt_*.txt` files beside `Bloodborne.exe`.
2. Open `Bloodborne.exe` and select the game folder containing `eboot.bin`.
3. Open **Picture & performance**, enable path tracing, choose **PT Quality** and an upscaler, then press **Play**.
4. Press **Insert** or **L3 + R3** for in-game settings. Use **F10** to switch lighting modes.

Try **Med** for lit fog or **Low** to turn volumetric fog off. **Custom** lets you set light bounces, reflections, water, fog, foliage and exposure individually. See `README-Windows.txt` for controls, saves and troubleshooting.

## Known issues

- Some areas can look too dark or too bright. You may see dense fog, noisy reflections or objects popping into view.
- If you started the game with path tracing disabled, you may need to restart once after enabling it. Some water surfaces also need a restart after you enable **PT Water**.
- Performance varies by scene and hardware. Crashes are possible.

## Reporting a problem

Report path tracing bugs on [BigYig's Discord](https://discord.gg/U3JJJhCj8).

For a visual issue, take two screenshots from the same spot and angle, using **F10** between them. Include the nearest lamp, how to reach the spot, your GPU and driver, PT preset and upscaler.

For a crash, click **Report** beside **Play**. If you've already started the game again, choose **Help → Report an earlier session**. Review the ZIP in `reports` for personal information before sharing it with the path tracing maintainers.

## Other downloads

- `bbport-pt-1.0.0-source.zip` contains the project source and build instructions.
- `bbport-pt-1.0.0-runtime-sources.zip` contains the matching sources, build recipes and signatures for all 145 MSYS2 DLLs, including FFmpeg and its codecs. Find each exact source URL and hash in `runtime-sources.csv` inside that ZIP.
- `fsr4vk-v0.4.3-amdfix-src.zip` contains the matching source for the bundled fsr4vk provider.
- `SHA256SUMS.txt` lists SHA-256 checksums for all four ZIP files.

This unofficial project builds on [Supermedo's Bloodborne for Windows 1.9.9](https://github.com/Supermedo/bloodborne_pc/releases/tag/windows-v1.9.9). Thanks to FromSoftware, Japan Studio and the contributors to bbport, shadPS4 and the Windows port. See `README.md` and the `licenses` folder in the Windows package for full credits and license terms.
