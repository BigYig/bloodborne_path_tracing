#!/usr/bin/env bash
# Builds dist/bbport-pt-windows/ (and dist/bbport-pt-windows.zip): Bloodborne.exe (the launcher, frozen
# with PyInstaller so players need no Python), bb-probe.exe with the MSYS2 CLANG64 DLLs it needs,
# the preparation scripts and run.py. Run from an MSYS2 CLANG64 shell after `bash build.sh --public`.
# Freezing uses Windows Python 3.14 only (PYTHON_VERSION below; python.org's installer or the Python
# install manager, `py -3.14`; WINPYTHON overrides) and a private venv in
# out/pyenv with PyInstaller. Includes the pinned fsr4vk provider and licenses, plus a
# corresponding-source ZIP beside the Windows ZIP. FSR 4 assets in fsr4_shaders/ are included when present.
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
source ./msys2-env.sh
# Write release outputs to a separate folder for candidate builds.
dist_dir=${BB_PT_DIST_DIR:-dist}
zip_only=0
if [[ ${1:-} == --zip-only ]]; then
    zip_only=1
elif [[ $# != 0 ]]; then
    echo 'Usage: bash packaging/windows/package.sh [--zip-only]' >&2
    exit 1
fi
# Only the public preset supplies binaries. The installed developer build stays separate.
build=out/gpu-public
if ! grep -qx 'BB_PT_BUILD:STRING=public' "$build/CMakeCache.txt"; then
    echo 'Build the public preset first with bash build.sh --public' >&2
    exit 1
fi
(cd gpu && cmake --build --preset public)

# A Windows Python (not MSYS2's) for PyInstaller, always of this minor version: it names the DLL in _internal
# (python314.dll). 1.9.5 was frozen with 3.12 and 1.9.6 with 3.14, whichever was found first, and an installation
# with files of both cannot start ("Failed to import encodings module"). Change it on purpose, with a release.
PYTHON_VERSION=3.14
python=${WINPYTHON:-}
if [[ -z $python ]]; then
    folder=Python${PYTHON_VERSION/./}
    local_appdata=${LOCALAPPDATA:-/c/Users/${USERNAME:-$(id -un)}/AppData/Local}
    for candidate in "/c/$folder/python.exe" "/c/Program Files/$folder/python.exe" \
                     "$local_appdata/Programs/Python/$folder/python.exe" \
                     "$local_appdata/Python/pythoncore-$PYTHON_VERSION-64/python.exe"; do
        [[ -x $candidate ]] && python=$candidate
    done
fi
# The Python launcher knows the versions the Python install manager put elsewhere.
if [[ -z $python ]] && command -v py >/dev/null 2>&1; then
    found_py=$(py -"$PYTHON_VERSION" -c 'import sys; print(sys.executable)' 2>/dev/null | tr -d '\r' || true)
    if [[ -n $found_py ]]; then python=$(cygpath -u "$found_py"); fi
fi
[[ -n $python ]] || {
    echo "Need Python $PYTHON_VERSION for Windows (python.org) or WINPYTHON=path\\to\\python.exe" >&2; exit 1; }
minor_of() { "$1" -c 'import sys; print("%d.%d" % sys.version_info[:2])' | tr -d '\r'; }
found=$(minor_of "$python")
if [[ $found != "$PYTHON_VERSION" ]]; then
    echo "$python is Python $found; the launcher is frozen with Python $PYTHON_VERSION (PYTHON_VERSION in $0)" >&2
    exit 1
fi
# Windows Python needs USERPROFILE (some MSYS2 shells start without it).
export USERPROFILE=${USERPROFILE:-$(cygpath -w "/c/Users/$(id -un)")}
# A venv made with another Python earlier would freeze that one: it is made anew.
if [[ -x out/pyenv/Scripts/python.exe && $(minor_of out/pyenv/Scripts/python.exe) != "$PYTHON_VERSION" ]]; then
    echo "out/pyenv has Python $(minor_of out/pyenv/Scripts/python.exe): made anew with $PYTHON_VERSION" >&2
    rm -rf out/pyenv
fi
if [[ ! -x out/pyenv/Scripts/python.exe ]]; then
    "$python" -m venv out/pyenv
fi
# Pillow draws the launcher's look (launcher/bbport_theme.py) and scales the cover art.
out/pyenv/Scripts/python.exe -m pip install -q --disable-pip-version-check 'pyinstaller==6.22.3' 'pillow==13.0.0'
echo "Freezing the launcher with Python $(minor_of out/pyenv/Scripts/python.exe)," \
     "PyInstaller $(out/pyenv/Scripts/python.exe -m PyInstaller --version | tr -d '\r')"
# The scripts run inside Bloodborne.exe (--script): the standard modules they import come along.
hidden=()
for module in argparse base64 bisect collections contextlib hashlib json re shutil struct tempfile \
              xml.etree.ElementTree urllib.request ctypes.wintypes; do
    hidden+=(--hidden-import "$module")
done
# Fail in a console-only frozen check before launching any windowed test. This
# catches missing SSL data/native libraries that an unfrozen Python test misses.
out/pyenv/Scripts/python.exe -m PyInstaller --noconfirm --clean --log-level WARN --console \
    --name launcher-runtime-check --distpath out/pyi-check --workpath out/pyi-check-work \
    --specpath out/pyi-check-work --paths "$(cygpath -w "$PWD/launcher")" \
    "$(cygpath -w "$PWD/packaging/windows/check_launcher_runtime.py")"
out/pyi-check/launcher-runtime-check/launcher-runtime-check.exe
out/pyenv/Scripts/python.exe -m PyInstaller --noconfirm --clean --log-level WARN --windowed \
    --name Bloodborne --icon "$(cygpath -w "$PWD/launcher/bloodborne.ico")" --distpath out/pyi-dist \
    --workpath out/pyi-work --specpath out/pyi-work --paths "$(cygpath -w "$PWD/scripts")" "${hidden[@]}" \
    --add-data "$(cygpath -w "$PWD/launcher/assets/fonts");assets/fonts" \
    --add-data "$(cygpath -w "$PWD/launcher/assets")/*.png;assets" \
    --add-data "$(cygpath -w "$PWD/launcher/assets")/*.jpg;assets" \
    "$(cygpath -w "$PWD/launcher/bbport_launcher_win.py")"
# Compare native files/data first, then check Python imports in the actual bundle
# through its existing --script role. The console runner limits it to 30 seconds.
out/pyi-check/launcher-runtime-check/launcher-runtime-check.exe --launcher \
    "$(cygpath -w "$PWD/out/pyi-dist/Bloodborne/Bloodborne.exe")" \
    "$(cygpath -w "$PWD/packaging/windows/check_launcher_runtime.py")"

# Keep test saves and cached settings out of the distributed files.
stage=$(mktemp -d out/pt-stage-XXXXXXXX)
dest=$stage/bbport-pt-windows
mkdir -p "$dest/bin" "$dest/launcher" "$dest/scripts" "$dest/patches"
cp -r out/pyi-dist/Bloodborne/. "$dest/"
llvm-strip -o "$dest/Play Bloodborne.exe" "$build/bb-play.exe"
cp launcher/bloodborne.ico launcher/bloodborne.png "$dest/launcher/"
# The executables without debug information (out/ keeps the symbols for crash reports).
for exe in bb-probe.exe bb-gpu-capabilities.exe bb-fg401-capabilities.exe; do
    llvm-strip --strip-debug -o "$dest/bin/$exe" "$build/$exe"
done
# Every DLL the executables load from the CLANG64 tree (SDL3, FFmpeg, ...). Not the Vulkan loader:
# the game uses the one the graphics driver installs in System32, as every release so far. On a PC
# with a graphics driver ldd finds that one; a build machine without one (CI) would ship CLANG64's.
ldd "$dest/bin/bb-probe.exe" "$dest/bin/bb-gpu-capabilities.exe" "$dest/bin/bb-fg401-capabilities.exe" |
    awk '/\/clang64\/bin\// && !/vulkan-1\.dll/ {print $3}' | sort -u | while read -r dll; do
        cp -u "$dll" "$dest/bin/"
    done
cp scripts/*.py scripts/game_files_0109.txt.gz "$dest/scripts/"
cp patches/Bloodborne.xml patches/redzone.json "$dest/patches/"
# Ship the authored world data beside bbport.ini. Learned locations, item state and
# player-specific settings are generated locally.
cp rt_areas.txt rt_lamp_marks.txt rt_mesh_marks.txt rt_sprite_marks.txt "$dest/"
# FSR 4.1.1: the original AMD DX12 runtime, loaded dynamically beside bb-probe.exe.
# The first build downloads AMD's SDK archive; subsequent builds verify the cached DLL.
out/pyenv/Scripts/python.exe packaging/windows/fetch_fsr411_dx12.py
cp out/fsr411-dx12/amd_fidelityfx_upscaler_dx12.dll "$dest/bin/"
# SDK 2.4 is separate: retain the original FSR4.1.1 and FG libraries above/below.
out/pyenv/Scripts/python.exe packaging/windows/fetch_fsr24_upscaling.py
mkdir -p "$dest/bin/fsr24"
cp out/fsr24/amd_fidelityfx_upscaler_dx12.dll out/fsr24/amd_fidelityfx_upscaler_vk.dll "$dest/bin/fsr24/"
out/pyenv/Scripts/python.exe packaging/windows/fetch_fg401_dx12.py
cp out/fsr411-dx12/amd_fidelityfx_framegeneration_dx12.dll \
   out/fsr411-dx12/amd_fidelityfx_loader_dx12.dll out/fsr411-dx12/D3D12Core.dll "$dest/bin/"
# SDK 2.4 FG is independent from the retained upscaling and 4.0.1 libraries.
out/pyenv/Scripts/python.exe packaging/windows/fetch_fg402_sdk24.py
mkdir -p "$dest/bin/fsr24"
cp out/fsr24/amd_fidelityfx_framegeneration_dx12.dll "$dest/bin/fsr24/"
# Vulkan FSR 4.1.1: share the launcher's pinned provider and file checks. Cache the
# provider and its corresponding source so subsequent package builds work offline.
out/pyenv/Scripts/python.exe packaging/windows/prepare_fsr4vk.py --stage "$dest/fsr4vk"
# Legacy CPU (Intel 3rd generation and older): the translation plan scripts/cpu_compat.py applies.
mkdir -p "$dest/tools" && cp tools/legacy-cpu-plan.json "$dest/tools/"
# Include the release notes beside the Windows setup guide for offline reference.
cp run.py LICENSE RELEASE_NOTES.md packaging/windows/README-Windows.txt "$dest/"
# Offline Chalice Glyphs (docs/LOCAL_CHALICE.md): the glyph catalog beside bb-probe.exe.
mkdir -p "$dest/bin/LocalChalice"
cp data/local_chalice/catalog.bin "$dest/bin/LocalChalice/"
# Include the player guides and their reference data.
mkdir -p "$dest/docs"
cp docs/RX6000_OBJECT_MOTION.md "$dest/docs/"
# The BB Report Tool the Discord helpers ask for: Help > Save a report runs it; a double-click does too.
cp packaging/windows/BB-Report-Tool.bat "$dest/"
if [[ -d fsr4_shaders ]]; then cp -r fsr4_shaders "$dest/"; fi
# DLSS (NVIDIA RTX): the MSVC-built bridge and NVIDIA's runtime, next to bb-probe.exe
# (packaging/windows/build_dlss.sh). Without them the DLSS option stays unavailable.
if [[ -f out/bbport_dlss.dll && -f out/nvngx_dlss.dll ]]; then
    cp out/bbport_dlss.dll out/nvngx_dlss.dll "$dest/bin/"
    # Ray Reconstruction (path tracing's denoiser), optional.
    if [[ -f out/nvngx_dlssd.dll ]]; then cp out/nvngx_dlssd.dll "$dest/bin/"; fi
    if [[ -f out/nvngx_dlssg.dll ]]; then cp out/nvngx_dlssg.dll "$dest/bin/"; fi
    mkdir -p "$dest/licenses" && cp out/NVIDIA-DLSS-LICENSE.txt "$dest/licenses/"
else
    echo "DLSS bridge not built (packaging/windows/build_dlss.sh): no DLSS in this package" >&2
fi
# Online co-op: the libraries compiled in (wepoll, cpp-httplib) and the MSYS2 DLLs it loads.
mkdir -p "$dest/licenses"
cp gpu/dlss_bridge/LICENSE.txt "$dest/licenses/bbport_dlss-LICENSE.txt"
cp gpu/third_party/wepoll/LICENSE "$dest/licenses/wepoll-LICENSE.txt"
cp gpu/third_party/httplib/LICENSE "$dest/licenses/cpp-httplib-LICENSE.txt"
cp packaging/windows/licenses/*.txt "$dest/licenses/"
cp packaging/windows/licenses/AMD-FSR-SDK-*.md "$dest/licenses/"
cp data/local_chalice/LICENSE-BB.Chalices.Reborn.txt "$dest/licenses/"
# Setup and provider requirements must be available in the downloaded package too.
mkdir -p "$dest/docs"
cp docs/FSR41_WINDOWS.md docs/FSR411_WINDOWS.md docs/OBJECT_MOTION_CACHE.md docs/ML_FRAME_GENERATION_WINDOWS.md "$dest/docs/"
cp docs/FSR24_UPSCALING.md "$dest/docs/"
cp docs/SDK24_ML_FG.md "$dest/docs/"
mkdir -p "$dest/docs/benchmarks"
cp docs/benchmarks/fsr411-vulkan-20261016.json "$dest/docs/benchmarks/"
cp docs/benchmarks/object-motion-cache-20261016.json docs/benchmarks/fsr-sewer-20261016.json "$dest/docs/benchmarks/"
cp docs/benchmarks/fsr411-sharpen-warehouse-20261020.json "$dest/docs/benchmarks/"
cp docs/benchmarks/ml-fg401-20261017.json "$dest/docs/benchmarks/"
cp docs/benchmarks/mlfg-sharpen-warehouse-20261020.json "$dest/docs/benchmarks/"
cp docs/benchmarks/ml-fg401-profile.ini "$dest/docs/benchmarks/"
cp launcher/assets/fonts/Cinzel-OFL.txt "$dest/licenses/Cinzel-OFL.txt"  # the launcher's fonts
cp launcher/assets/fonts/Inter-LICENSE.txt "$dest/licenses/Inter-OFL.txt"
# Where the online code comes from (shadPS4 0.20, Awaken's port).
cp gpu/bbnet/SHADNET-PORT.md "$dest/licenses/online-code-NOTICE.md"
out/pyenv/Scripts/python.exe packaging/windows/stage_pt_notices.py \
    "$(cygpath -w "$dest")" "$(cygpath -w "$msys2_root")"
# Record the exact runtime DLLs and ship their notices before creating the archive.
out/pyenv/Scripts/python.exe packaging/windows/stage_release_notices.py \
    "$(cygpath -w "$dest")" "$(cygpath -w "$msys2_root")"
find "$dest" -name __pycache__ -prune -exec rm -r {} +
# The program files of this version (bbport-files.json): run.py and Help find mixed versions with it.
out/pyenv/Scripts/python.exe packaging/windows/check_pt_package.py \
    "$(cygpath -w "$dest")" "$(cygpath -w "$msys2_root")"
out/pyenv/Scripts/python.exe scripts/package_files.py --write "$dest" "$(sed -n "s/^VERSION = '\(.*\)'$/\1/p" launcher/bbport_launcher_win.py)-pt"
mkdir -p "$dist_dir"
# Publish this source archive alongside the Windows ZIP; SOURCE.txt names both the
# companion archive and its original download. Keep it outside the playable folder.
cp out/fsr4vk/fsr4vk-v0.4.3-amdfix-src.zip "$dist_dir/"
play=$dist_dir/bbport-pt-windows
out/pyenv/Scripts/python.exe -c \
    "import shutil,sys; shutil.make_archive(sys.argv[1], 'zip', sys.argv[2])" \
    "$(cygpath -w "$play")" "$(cygpath -w "$stage")"

# An existing playable installation may contain saves, local changes or a running game.
# Leave it alone. The newly built ZIP is always available separately.
if [[ $zip_only == 0 && ! -e $play ]]; then
    cp -r "$dest" "$play"
elif [[ $zip_only == 0 ]]; then
    echo "Kept existing $play. Extract the new ZIP into a fresh folder." >&2
fi
du -sh "$dest" "$play.zip"
