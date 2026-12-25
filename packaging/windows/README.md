# Building Bloodborne Path Tracing for Windows

The port builds and runs natively on 64-bit Windows 10 (1903+) / 11 with the same sources as
on Linux. Players: see `README-Windows.txt` (it ships in the package).

## Build

Install [MSYS2](https://www.msys2.org) (`winget install MSYS2.MSYS2`), open the
**MSYS2 CLANG64** shell and install the toolchain and libraries (the counterpart of
`shell.nix`):

```bash
pacman -S --needed git patch \
  mingw-w64-clang-x86_64-{toolchain,cmake,ninja,pkgconf,python} \
  mingw-w64-clang-x86_64-{vulkan-headers,vulkan-loader,vulkan-memory-allocator,glslang} \
  mingw-w64-clang-x86_64-{sdl3,fmt,boost,robin-map,xxhash,ffmpeg,zydis} \
  mingw-w64-clang-x86_64-{spirv-tools,spirv-headers,spirv-cross} \
  mingw-w64-clang-x86_64-{protobuf,openssl,zlib,miniupnpc,nlohmann-json}
```

The [bundled dependencies](../../docs/DEPENDENCIES.md) include the patched FSR-Vulkan source.
Run the following commands from the project root as needed.

```bash
bash build.sh --dev                # local build with World Editor, installed into out/
BB_GAME_DIR=F:/path/to/CUSA03173 python run.py
python launcher/bbport_launcher_win.py
bash build.sh --public             # Release build in out/gpu-public/
bash packaging/windows/package.sh  # dist/bbport-pt-windows/ and .zip: Bloodborne.exe + DLLs
```

The CLANG64 CMake presets in `gpu/` are called `dev` and `public`. The build script
configures the selected preset. Running it without
a flag selects `dev`. Packaging only accepts the public preset and rebuilds it
before freezing the launcher. A first run creates a playable folder alongside
the ZIP. Later runs leave an existing playable folder untouched.

For a developer start, put your local game directory on one line in the ignored
`out/game-dir.txt`. An explicit `BB_GAME_DIR` takes precedence. Without either,
the runners look for a retail-region folder beside the checkout, starting with
`CUSA03173`. For the packaged version,
open `Bloodborne.exe` and select your game directory. The launcher remembers it
in `%APPDATA%/bbport-pt-launcher/settings.json`. Keep the PT installation in a
separate folder from the original port.

The launcher and Insert menu share `rt_quality`. Individual INI values retain
your Custom settings while a preset is active. The World Editor is available
in the developer overlay only.

| Custom option | Preset behavior | Effect |
| --- | --- | --- |
| Extra indirect light samples | High, Ultra | Two rays per indirect cache update with at least two light bounces |
| Extra rough reflection samples | Ultra | One more ray for medium and rough surfaces, capped at the glossy ray count |
| Fog quality | Med uses Fine, High and Ultra use Ultra | Choose Coarse, Normal, Fine, Very fine or Ultra while volumetric fog is on. Low disables fog. |
| PT Water | On by default across presets | Trace reflections and refraction on water. Some surfaces need a restart after enabling it. |
| Disable player light and Disable fill lights | Saved across presets | Switch off the player's invisible lamp and the map's fill lights independently. |
| Eye adaptation and Glare | Saved across presets | Exposure adjusts automatically when enabled. Glare also works with adaptation off. |
| Keep game's own fog | Saved across presets | Use full game fog without PT far haze. Local mist and authored area settings stay intact. |
| RT foliage | Off on Low | Med uses solid leaves for bounced light. High and Ultra trace leaf cutouts and let light through. |

Fog and PT Water both require reflections. Each has its own switch. PT Water
retains its saved value across preset changes. At high render
resolutions, the fog grid's memory limit can give Very fine and Ultra the same resolution.

For build/CI checks, `bash packaging/windows/package.sh --zip-only` creates the
ZIP from fresh staging files and leaves an existing playable
`dist/bbport-pt-windows/` copy untouched.
Both modes also write `dist/fsr4vk-v0.4.3-amdfix-src.zip`. Publish this
corresponding-source archive alongside the player, project source, runtime source archive
and SHA-256 checksums. Keep the filenames in `RELEASE_NOTES.md` and `THIRD_PARTY.md` in sync.

### Runtime sources for v1.0.0

The player package checks DLL names and SHA-256 hashes against
[`runtime-sources.csv`](runtime-sources.csv). The inventory describes this release.
A new MSYS2 toolchain may produce a different DLL set. Review its package ownership,
matching source versions, hashes and notices before updating the inventory.

For each distinct `source_url`, download the original MSYS2 archive and its adjacent
`.sig` file into a local cache. Use the basename in `archive_member` for the file on disk.
Verify each detached signature against a trusted MSYS2 keyring. Keep the signatures and
archive bytes intact. For example, from an MSYS2 shell with a populated local cache, run

```bash
set -e
for archive in out/runtime-cache/*.src.tar.zst; do
    gpgv --keyring /etc/pacman.d/gnupg/pubring.gpg "$archive.sig" "$archive"
done
python packaging/windows/runtime_sources.py --cache out/runtime-cache --output out/bbport-pt-1.0.0-runtime-sources.zip
python packaging/windows/runtime_sources.py --check out/bbport-pt-1.0.0-runtime-sources.zip
```

The helper checks hashes and archive contents. Verify signature authenticity separately.
Use a fresh output path. The first-run graphics agreement is specific to the installed
supplier files. Its local fingerprint covers the displayed documents. Changing the groups
or the documents triggers a new review. The internal runner never accepts on a user's behalf.

`run.py` is the Windows `run.sh` (same variables; works from a plain Windows Python too).
The FSR 4.1 integration initializes installed-driver discovery for the GUI,
`--run` and direct `run.py` starts; see [FSR 4.1 on Windows](../../docs/FSR41_WINDOWS.md).
The package freezes the launcher with PyInstaller (a private venv in `out/pyenv`, from a
python.org Python) into `Bloodborne.exe`, which also runs `run.py` (`--run`), the preparation
scripts (`--script`) and the game without the window (`--play`): players need no Python.
`Play Bloodborne.exe` (`packaging/windows/play.c`) is a small native program that runs
`Bloodborne.exe --play` from its folder and waits for it, for players who want to start the
game directly with the saved settings.
`patches.py` applies the 1.09 patches only to a 1.09 game (`BB_FORCE_PATCHES=1` overrides);
`run.py` then runs other versions at 30 FPS with live resolution changes.
From a source tree it adds `C:\msys64\clang64\bin` (or `$MSYS2_ROOT`) to `PATH` for the DLLs.
`bash tools/fetch_fsr4_assets.sh` works in the CLANG64 shell as on Linux.

For FSR 4.1.1, choose **FSR 4.1 (experimental)** and open **FSR 4.1 Settings**.
Select **AMD DX12** or **Vulkan (fsr4vk)** under version 4.1.1.
`package.sh` prepares AMD's original 4.1.1 runtime from
the pinned official SDK archive (about 127 MB on the first build), verifies its
hash, and includes the DLL with AMD's license/notices. The cached runtime is in
`out/fsr411-dx12/`. The fsr4vk provider with the AMD Windows fix is also included,
with its licenses and patch/source notice. `prepare_fsr4vk.py` verifies and caches
the provider and corresponding source under `out/fsr4vk/`; the first build
downloads about 14 MB of runtime files and 61 MB of source. Later builds reuse
the verified cache. Graphics -> **Download fsr4vk** repairs missing or changed
files. See [FSR411_WINDOWS.md](../../docs/FSR411_WINDOWS.md) for
source setup, requirements, synchronization and the uncapped Hunter's Dream
comparison. The package also ships that document under `docs/`.

The Windows 1.9.9 assets include the pinned AMD SDK 2.4 DX12 and Vulkan upscaling
runtimes and ML-FG 4.0.2 in `bin/fsr24/`, plus the SDK notice. The package also
includes the offline Chalice catalog and its license.

DLSS is optional. To match this build, check out [NVIDIA DLSS v310.9.1](https://github.com/NVIDIA/DLSS/tree/v310.9.1)
and run `DLSS_SDK_ROOT=<checkout> bash packaging/windows/build_dlss.sh`. MSVC builds
`bbport_dlss.dll` separately. Its source is MIT licensed. The script copies the bridge and
NVIDIA's Super Resolution, Frame Generation and Ray Reconstruction runtimes beside
`out/bb-probe.exe`. See `licenses/NVIDIA-DLSS-LICENSE.txt` for the SDK terms and
`licenses/bbport_dlss-LICENSE.txt` for the bridge notice in the package.

NGX uses the project GUID in `gpu/dlss_bridge/bbport_dlss_bridge.cpp` to identify the application.
Keep it stable across builds and releases. An independent fork should generate its own GUID once
and rebuild the bridge. Set `BB_PT_DIST_DIR` to a fresh directory to package a separate candidate.
The renderer loads the bridge at runtime (`vk_dlss.cpp`) and passes scene color, depth,
render-pixel motion vectors and jitter. `BB_DLSS=0` turns it off.

The launcher texts are written in English with the Russian beside them; the other languages
are in `launcher/bbport_lang.py` (one list per language in the order of `KEYS`; a missing or
empty text falls back to English). The FSR 4.1.1 controls/status texts are merged from
`launcher/bbport_lang_fsr411.py`, with complete entries for all 13 languages.
The icon (`launcher/bloodborne.ico`/`.png`: the launcher's emblem on a dark tile) is made from
`launcher/assets/emblem.png` by `packaging/windows/make_icon.py` and built into
`Bloodborne.exe`, `Play Bloodborne.exe`, `bb-probe.exe` (the game window) and
`bb-gpu-capabilities.exe`.

## What is different from Linux

| Linux | Windows |
|---|---|
| `mov rax, fs:[0]` rewritten to `gs:[0]`, GS base set with `arch_prctl` | GS is the TEB and cannot move. The loader rewrites the displacement to `gs:[0x1480 + 8*slot]` (the TEB's `TlsSlots[slot]`, same 9-byte instruction) and each guest thread keeps its TCB in that TLS slot. The slot is claimed first thing in `main` (Vulkan drivers take many). |
| One memfd for direct + flexible memory, `mmap(MAP_FIXED)` views | A pagefile-backed section; the PS4 range 64 GiB–1 TiB is reserved as one placeholder and views replace placeholders (`VirtualAlloc2`/`MapViewOfFile3`, as in shadPS4). Partial unmaps split views and restore page protections (GPU tracking). |
| `-no-pie`, heap below 1 TiB | `--disable-high-entropy-va`: heaps and thread stacks stay low and out of the PS4 range. |
| SIGSEGV handler, `sigsetjmp` recovery | Vectored exception handler; `bb_setjmp`/`bb_longjmp` (`src/compat_win.c`) restore all Win64 callee-saved registers without SEH unwinding (guest frames have no unwind data; clang's `__builtin_longjmp` restores a wrong frame pointer on Win64). |
| Guest thread stacks from `runtime_low_map` | Windows allocates them, fully committed (`pthread_attr_setstacksize`): guest code has no stack probes and would skip the guard page. The main thread stack is 16 MiB committed. |
| glibc `nanosleep`, monotonic condition variables | High-resolution waitable timers (`compat_sleep_ns`; winpthreads' sleep rounds to 15.6 ms); semaphore deadlines use `CLOCK_REALTIME` (winpthreads rejects monotonic condition variables). |
| `libbbgpu.so` | `libbbgpu.a`, linked into `bb-probe.exe` by CMake (`gpu/CMakeLists.txt`), with a manifest for UTF-8 paths and long paths. |
| `execlp bash run.sh` (in-game restart) | `run.py` puts its command line in `BB_RESTART_COMMAND`; the new launch waits for the old process (`--after PID`). The launcher keeps the game in a job object. |
| Mod overlay with symlinks | Symlinks when allowed (Developer Mode), else junctions for folders and hard links for files. |

Diagnostics added on the way: `BB_FRAME_DUMP_TRIGGER=<file>` writes the guest display buffer
and the presented image of the next frame to `BB_DUMP_DIR` (raw 32-bit pixels), which also
works for menus and movies.

Not ported: the watchdog/`--timeout` thread dumps (Linux signals), userfaultfd tracking
(`BB_UFFD`), MangoHud, PGO (GCC flags), the GTK launcher (`launcher/bbport_launcher_win.py`, Tkinter, replaces it), and
the `tests/` programs (several use Linux-only APIs).
