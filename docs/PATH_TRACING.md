# Path tracing guide

This Windows build is an unofficial path-tracing fork based on Supermedo’s `windows-v1.9.9`
release. The renderer traces direct and indirect lighting, glossy reflections, water and
volumetric fog. Use **F10** to switch PT off and restore the game’s original lighting.

## Settings

Choose a PT preset in the launcher under **Picture & performance**. Low, Med, High and Ultra
trade image quality for GPU cost. Choose **Custom** in the in-game menu (**Insert**, or **L3 + R3**)
to adjust bounce count, reflection rays, fog quality and foliage separately.

- **PT Water** traces water reflection and refraction. It requires RT reflections and some water
  surfaces take effect after a restart. When disabled, the game’s water rendering remains the
  fallback.
- **Volumetric fog** and PT Water both require reflections. With reflections enabled,
  fog can remain active while PT Water is off.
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
