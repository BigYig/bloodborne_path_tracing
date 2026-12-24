#!/usr/bin/env bash
# Build the optional MSVC bridge separately from the game. Ship it with the NVIDIA runtimes
# for Super Resolution, Ray Reconstruction and Frame Generation and the matching SDK license.
# Needs Visual Studio 2022 (Build Tools) and a checkout of https://github.com/NVIDIA/DLSS:
#   DLSS_SDK_ROOT=/path/to/DLSS bash packaging/windows/build_dlss.sh
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
sdk=${DLSS_SDK_ROOT:?Set DLSS_SDK_ROOT to a checkout of github.com/NVIDIA/DLSS}
cmake=${CMAKE_EXE:-cmake}
# CMAKE_GENERATOR: another Visual Studio generator, e.g. "Visual Studio 18 2026".
generator=${CMAKE_GENERATOR:-Visual Studio 17 2022}
# Only the Vulkan headers: MSYS2's C headers must not reach MSVC.
rm -rf out/vkinclude && mkdir -p out/vkinclude
cp -r /c/msys64/clang64/include/vulkan /c/msys64/clang64/include/vk_video out/vkinclude/
"$cmake" -S gpu/dlss_bridge -B out/dlss-bridge -G "$generator" -A x64 \
    -DDLSS_SDK_ROOT="$(cygpath -m "$sdk")" -DVULKAN_INCLUDE="$(cygpath -m "$PWD/out/vkinclude")"
"$cmake" --build out/dlss-bridge --config Release
# nvngx_dlssd.dll: Ray Reconstruction (path tracing's denoiser); nvngx_dlssg.dll: Frame
# Generation.
cp out/dlss-bridge/Release/bbport_dlss.dll "$sdk/lib/Windows_x86_64/rel/nvngx_dlss.dll" \
    "$sdk/lib/Windows_x86_64/rel/nvngx_dlssd.dll" "$sdk/lib/Windows_x86_64/rel/nvngx_dlssg.dll" \
    out/
cp "$sdk/LICENSE.txt" out/NVIDIA-DLSS-LICENSE.txt
echo "DLSS bridge ready: out/bbport_dlss.dll, out/nvngx_dlss.dll, out/nvngx_dlssd.dll, out/nvngx_dlssg.dll"
