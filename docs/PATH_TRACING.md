# Path tracing guide

This Windows build is an unofficial path-tracing fork based on Supermedo’s `windows-v1.9.9`
release. The renderer traces direct and indirect lighting, glossy reflections, water and
volumetric fog. Use **F10** to switch PT off and restore the game’s original lighting.

## Settings

Choose a PT preset in the launcher under **Picture & performance**. Low, Med, High and Ultra
trade image quality for GPU cost. Choose **Custom** in the in-game menu (**Insert**, or **L3 + R3**)
to adjust bounce count, reflection rays, fog quality and foliage separately.

- **Path tracing** offers Standard and Probabilistic light sampling. With DLSS Ray
  Reconstruction and reflections enabled, Probabilistic shares rays between indirect light
  and rough reflections. Select Standard if you notice grain in motion. Leave **Stabilize
  rough reflections** off if bright points flicker while moving.
- Under **Custom**, **Foliage classification** defaults to Automatic. **Marks only** limits
  static foliage to marked meshes and can miss plants in areas with incomplete marks.
- The **Volumetric fog** tab contains fog quality and physics. Its optimization settings
  apply across presets. **Update still fog every other frame** is on by default and saved.
  Settled fog cells alternate lighting samples and reuse the prior frame's result between
  samples. Fast-moving fog and newly visible fog without a history update every frame.
  The physics area spans 16 to 32 metres around the camera. Smaller areas shorten the reach
  of wakes while preserving the same detail nearby. The other optimization options, for
  offscreen lighting, nearby layers and parallel filtering, default to off.
- **Post-processing** includes sharpening and color presets. Choose **Original** for the
  default colors, press **Hold for Original** to preview them or use **Split grade** to
  compare both looks side by side.
- **PT Water** traces water reflection and refraction. It requires RT reflections and some water
  surfaces take effect after a restart. When disabled, the game’s water rendering remains the
  fallback.
- **Volumetric fog** works with **RT reflections** and **PT Water** switched off.
- Under **Path tracing > Reflections**, adjust metal highlights, glass transparency,
  refraction and mirror detail. Glass reflections default to 1.00 and glass grime to 0.30.
  In developer builds, **World Editor > Reflections** contains both sliders and
  the overall reflection strength slider.
- Only meshes marked **Glass** get glass shading. Mark one placement to affect just that
  copy or mark the model to affect every matching copy. A placement can override its
  model with **Not glass or mirror**. Mirrors and tinted windows have separate marks.
- **Keep game’s own fog** restores the original fog and disables PT far haze. Local mist and
  authored area settings remain active.
- **F10** switches to stock game lighting. Re-enable PT with F10. If the RT scene was not prepared
  at startup, restart the game once.
- **DLSS Ray Reconstruction** is optional and requires a supported GeForce RTX GPU. The built-in
  denoiser works without DLSS.

## Windows source build

Use MSYS2 CLANG64 and install the prerequisites in
[`packaging/windows/README.md`](../packaging/windows/README.md). The public preset defines
`BB_PT_PUBLIC` and omits developer-only World Editor controls.

```bash
bash build.sh --public
```

The [dependency list](DEPENDENCIES.md) records the six bundled revisions.
