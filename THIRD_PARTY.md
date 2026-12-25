# Third-party software and source downloads

Bloodborne Path Tracing v1.0.0 for Windows · 25 December 2026

This release modifies Supermedo's [Windows 1.9.9 port](https://github.com/Supermedo/bloodborne_pc/tree/17b8264ff178d46a90024a046293d16e35865fb6) with path-traced lighting, reflection and fog passes, area settings, a Windows launcher and release packaging. The authors and copyright holders named in the source files retain their rights. Original game files are excluded.

## Where to get the source

The release provides the following downloads alongside the Windows ZIP, at no extra charge. Use `SHA256SUMS.txt` to check the downloads.

| Download | Contents |
| --- | --- |
| `bbport-pt-1.0.0-source.zip` | This fork's source, modifications, interface files, tests, vendored sources, shaders and build scripts. Start with `README.md`, `packaging/windows/README.md` and `docs/DEPENDENCIES.md`. |
| `bbport-pt-1.0.0-runtime-sources.zip` | The original MSYS2 source packages for the 145 CLANG64 DLLs in the player, with package recipes, patches and detached signatures. These include FFmpeg, x264, x265 and Xvid. |
| `fsr4vk-v0.4.3-amdfix-src.zip` | Corresponding source for the fsr4vk provider. See `fsr4vk/SOURCE.txt` in the player. |

To find the source for a DLL, look up its path in `licenses/runtime-sources.csv` in the player, `packaging/windows/runtime-sources.csv` in the project source, or `runtime-sources.csv` in the runtime source ZIP. The `archive_member` column names its source package. The `source_url` column points to the same version in the [MSYS2 archive](https://repo.msys2.org/mingw/sources/). Each row includes SHA-256 hashes for the DLL and source package. License labels reflect MSYS2 package metadata. The licenses in the packages describe the terms for individual files.

For example, `bin/avcodec-63.dll` comes from `msys2/mingw-w64-ffmpeg-9.0.2-1.src.tar.zst`. The package includes FFmpeg 9.0.2 and the MSYS2 build instructions. Extract a source package with a Zstandard-capable tar reader. Read its `PKGBUILD` before rebuilding with the CLANG64 toolchain. Several binary packages can share one source package.

## Free software

The port's own code uses GPL version 2 or later. The combined program includes GPL version 3 or later modules and is distributed under GPL version 3 or later. See `LICENSE` and `licenses/GPL-3.0.txt` in the player. This Windows build uses [FFmpeg](https://ffmpeg.org/) with GPL and version 3 features enabled. FFmpeg is licensed here under GPL version 3 or later. Copyright belongs to the FFmpeg developers and the other contributors identified in its source.

The shared libraries retain their individual licenses. You may replace LGPL libraries with compatible modified versions and reverse engineer the application to debug your changes to those libraries. A package check can flag a changed DLL. Build and test modified copies in a separate folder using the supplied source. The graphics component terms do not restrict rights granted under the GPL, LGPL, MPL or other free software licenses.

The player's `licenses/msys2/` and `licenses/additional/msys2/` folders contain notices for the CLANG64 packages. See `licenses/vendored/` and the files directly in `licenses/` for the bundled render and support libraries. The FSR 4 v07 assets have their own notice in `fsr4_shaders/LICENSE-FSR4-v07.txt`. Their source location is pinned in `tools/fetch_fsr4_assets.sh`.

## Windows launcher

The frozen launcher uses CPython 3.14.7, Tcl/Tk 9.0.4 and Pillow 13.0.0. PyInstaller 6.22.3 packages the application under its bootloader exception. Their notices, including the notices supplied with Python and Pillow, are in `licenses/additional/launcher/`. Refer to the original distributions of [Python](https://www.python.org/downloads/release/python-3147/), [Pillow](https://pypi.org/project/pillow/13.0.0/) and [PyInstaller](https://pypi.org/project/pyinstaller/6.22.3/) for their sources.

## Graphics components

Read `COMPONENT_TERMS.md` and the supplier terms below before using the separately licensed graphics files. License paths are relative to the Windows package.

- **NVIDIA** — `bin/bbport_dlss.dll` is the optional bridge. Its source is in `gpu/dlss_bridge` under the MIT notice in `licenses/bbport_dlss-LICENSE.txt`. Its NVIDIA SDK components and the three NVIDIA release DLLs `nvngx_dlss.dll`, `nvngx_dlssg.dll` and `nvngx_dlssd.dll` are covered by the [NVIDIA RTX SDKs license and supplement](https://github.com/NVIDIA/DLSS/blob/v310.9.1/LICENSE.txt) in `licenses/NVIDIA-DLSS-LICENSE.txt`. NVIDIA, GeForce RTX and DLSS are trademarks of NVIDIA Corporation.
- **Microsoft** — The x64 `bin/D3D12Core.dll` is from [Microsoft.Direct3D.D3D12 1.616.0](https://www.nuget.org/packages/Microsoft.Direct3D.D3D12/1.616.0). See `licenses/Microsoft-D3D12-Agility-LICENSE.txt` and `licenses/additional/graphics/Microsoft-1.616.0-distributable-files.txt`.
- **AMD** — The three AMD DLLs directly in `bin/` match the upscaler, frame generation and loader files in [SDK 2.3.0](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/60f4ea81909200d8542eca14dccb2628b763a9a3/Kits/FidelityFX/signedbin). See `licenses/AMD-FSR-SDK-LICENSE.md` and `licenses/AMD-FSR-SDK-NOTICES.md`. The three AMD DLLs under `bin/fsr24/` match the DX12 and Vulkan upscalers and DX12 frame generation file in [SDK 2.4.0](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/signedbin). See `licenses/AMD-FSR-SDK-2.4-LICENSE.md` and `licenses/additional/graphics/AMD-FSR-SDK-2.4-NOTICES.md`. The SDK licenses specify exceptions by filename.

For full project credits, see `README.md`. This project is independent of the named suppliers.
