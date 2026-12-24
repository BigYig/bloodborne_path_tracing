#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
if [[ ${1:-} == --software ]]; then
    shift
    if [[ -z ${VK_DRIVER_FILES:-} ]]; then
        for candidate in /run/opengl-driver/share/vulkan/icd.d/lvp_icd*.json /usr/share/vulkan/icd.d/lvp_icd*.json; do
            if [[ -f $candidate ]]; then export VK_DRIVER_FILES=$candidate; break; fi
        done
    fi
    if [[ -z ${VK_DRIVER_FILES:-} ]]; then echo 'Lavapipe not found; set VK_DRIVER_FILES.' >&2; exit 1; fi
    export VK_LOADER_LAYERS_DISABLE='~implicit~'
fi
# BB_PREBUILT=1 (packaged builds, the AppImage): out/bb-probe and its GPU library are installed
# next to this script; nothing is built and no nix-shell is needed.
# BB_DATA_DIR: writable directory for the generated files (out/), saves (user/) and bbport.ini;
# by default this directory.
data=${BB_DATA_DIR:-.}
out=$data/out
mkdir -p "$out"
export BB_CONFIG=${BB_CONFIG:-$data/bbport.ini}
# FSR 4.1.1 assets (tools/fsr4cap/build_assets.sh): next to run.sh or in the data directory.
if [[ -z ${BB_FSR411_DIR:-} && ! -d fsr4_411 && -d $data/fsr4_411 ]]; then
    export BB_FSR411_DIR=$data/fsr4_411
fi
# FSR 4.1.2 replay set (build_assets.sh with FSR_VERSION=4.1.2), looked up the same way.
if [[ -z ${BB_FSR412_DIR:-} && ! -d fsr4_412 && -d $data/fsr4_412 ]]; then
    export BB_FSR412_DIR=$data/fsr4_412
fi
if [[ -z ${BB_PREBUILT:-} && -z ${BB_IN_NIX_SHELL:-} ]] && ! { command -v pkg-config >/dev/null && pkg-config --exists vulkan sdl3; } && command -v nix-shell >/dev/null; then
    args=''; if (( $# )); then args=$(printf '%q ' "$@"); fi
    exec env BB_IN_NIX_SHELL=1 nix-shell shell.nix --run "bash run.sh $args"
fi
if [[ -z ${PYTHON:-} ]]; then
    PYTHON=$(command -v python3 || true)
    if [[ -z $PYTHON ]]; then
        for candidate in /nix/store/*-python3-*/bin/python3; do
            if [[ -x $candidate ]]; then PYTHON=$candidate; break; fi
        done
    fi
fi
if [[ -z ${PYTHON:-} ]]; then echo 'Install Python 3 or set PYTHON.' >&2; exit 1; fi
# Resolve the game the same way as run.py, including the local developer setting.
export PYTHONUTF8=1
game=$("$PYTHON" scripts/game_dir.py resolve "$data")
# Native Windows Python writes CRLF even when a shell consumes its output.
game=${game%$'\r'}
original_game=$game
# The steps run.py does on Windows (scripts/linux_start.py), with its answers in a file read with
# Bash builtins. They never stop a start; a variable a step set for the previous start is
# recomputed, since the in-game restart inherits this environment.
groups=unknown
layer_args=()
extra_patches=${BB_PATCHES:-}
start_step() {
    local results=$out/linux-start.txt line status=0
    : > "$results"
    "$PYTHON" scripts/linux_start.py "$@" --results "$results" || status=$?
    while IFS= read -r line || [[ -n $line ]]; do
        line=${line%$'\r'}
        case $line in
            env\ *) line=${line#env }; export "${line%%=*}=${line#*=}" ;;
            unset\ *) unset "${line#unset }" ;;
            layer\ *) layer_args+=(--layer "${line#layer }") ;;
            groups\ *) groups=${line#groups } ;;
            live\ *) live=${line#live } ;;
            patch\ *) extra_patches=${extra_patches:+$extra_patches;}${line#patch } ;;
        esac
    done < "$results"
    return "$status"
}
# Rebirth, Quit to Desktop and PC Settings add game code (patches.py), their texts are layers: no
# game code without the texts.
without_port_layers() {
    export BB_QUIT_TO_DESKTOP=0 BB_PC_MENU=0 BB_REBIRTH=0
    layer_args=()
}
if ! start_step before-view --game "$game" --out "$out" --config "$BB_CONFIG" --user "${BB_USER_DIR:-$data/user}"; then
    echo 'Start: the menu layers were not made; the game starts without them' >&2
    without_port_layers
fi
mod_args=(--out "$out" --mods-dir "${BB_MODS_DIR:-$data/mods}" --config "${BB_MODS_CONFIG:-$data/mods.json}"
    --enabled "${BB_MODS_ENABLED:-1}")
if ! view=$("$PYTHON" scripts/mods.py "$game" "${mod_args[@]}" "${layer_args[@]}"); then
    echo 'Mods: the game view could not be made; starting without Quit to Desktop, PC Settings and Rebirth' >&2
    without_port_layers
    view=$("$PYTHON" scripts/mods.py "$game" "${mod_args[@]}")
fi
game=${view%$'\r'}
# Keep the merged view until the probe exits. Python compares native paths so a Windows
# path and its Git Bash spelling cannot make the original game look like a generated view.
if "$PYTHON" scripts/game_dir.py is-overlay "$game" "$original_game"; then
    mod_game=$game
    trap '"$PYTHON" scripts/game_dir.py cleanup "$mod_game" "$original_game"' EXIT
fi
"$PYTHON" scripts/prepare.py "$game" --out "$out"
"$PYTHON" scripts/link_libc.py "$game" --out "$out"
"$PYTHON" scripts/link_modules.py "$game" --out "$out"
# Legacy CPU profile (scripts/cpu_compat.py): bb-probe's CPU check lets such a CPU start.
if "$PYTHON" -c 'import json,sys; sys.exit(0 if json.load(open(sys.argv[1])).get("cpu_compat",{}).get("enabled") else 1)' "$out/link.json"; then
    export BB_CPU_COMPAT=1
else
    unset BB_CPU_COMPAT
fi
"$PYTHON" scripts/content_profile.py "$game" --out "$out" --sku "${BB_CONTENT_SKU:-full}"
# Sizes chosen below for the previous launch are recomputed after an in-game restart.
if [[ ${BB_AUTO_RENDER_RES:-} == 1 ]]; then
    unset BB_RENDER_RES BB_OUTPUT_RES BB_AUTO_RENDER_RES
fi
if [[ ${BB_AUTO_GUEST_RES:-} == 1 ]]; then
    unset BB_GUEST_RES BB_AUTO_GUEST_RES
fi
# BB_RENDER_RES=WxH explicitly sets the game's render resolution (a patch at start).
# Frame rate: BB_FPS=uncap (default; delta-time patch, vblank follows the display),
# 60/90 (fixed-timestep patches) or 30 (unpatched). BB_PATCHES adds patch names ("a;b").
fps=${BB_FPS:-uncap}
# The frame rate patches are for the clean 01.09 eboot.bin; any other keeps the game's 30 FPS timing.
if [[ $groups != unknown && ,$groups, != *,fps,* ]]; then fps=30; fi
if [[ -n ${BB_PROBE:-} ]]; then
    probe_path=$BB_PROBE
    if [[ $OSTYPE == msys* ]]; then probe_path=${probe_path//\\//}; fi
    caps=$(dirname -- "$probe_path")/bb-gpu-capabilities
elif [[ -n ${BB_PREBUILT:-} ]]; then caps=bin/bb-gpu-capabilities
else caps=out/bb-gpu-capabilities; fi
# bbport.ini output_res other than 1080p (720p for the Steam Deck, 1440p, 2160p): the whole game
# renders at the preset's size of the output (a patch), the upscaler fills the output, the UI is
# drawn at the output size. Preset and output changes need a restart.
# Live resolution changes keep the guest at 1920x1080 and scale host targets at run time instead
# (output and presets change in the menu without a restart, but post-processing stays at 1080p
# and scene targets are copied back: much slower on the Steam Deck and older GPUs). Chosen by
# BB_LIVE_RES=0/1, else bbport.ini live_resolution=0/1/auto (auto: the GPU check, strong
# discrete GPUs get them, except above 1080p with depth of field on); off when unset. 1080p
# output and TAA always use the live path.
if [[ -z ${BB_RENDER_RES:-} ]]; then
    read -r scaled_render scaled_output < <("$PYTHON" scripts/patches.py --print-scaled --settings "$BB_CONFIG") || true
    scaled_output=${scaled_output%$'\r'}
fi
live=0
if [[ -n ${scaled_output:-} ]]; then
    live=${BB_LIVE_RES:-}
    # Bash builtins only: the AppImage's PATH has no sed/grep (a missing one ended run.sh silently).
    dof=1
    if [[ -z $live && -f $BB_CONFIG ]]; then
        while IFS= read -r line || [[ -n $line ]]; do
            line=${line%$'\r'}
            [[ $line =~ ^live_resolution=([01]|auto)$ ]] && live=${BASH_REMATCH[1]}
            [[ $line =~ ^effect_dof=([01])$ ]] && dof=${BASH_REMATCH[1]}
        done < "$BB_CONFIG"
    fi
    # auto keeps the startup patch above 1080p with depth of field on: in the live path the
    # game's depth of field composite blurs scenes larger than its 1920x1080 (run.py
    # auto_live_blurs_dof).
    if [[ $live == auto && $dof == 1 && $scaled_output =~ ^([0-9]+)x([0-9]+)$ ]] &&
       (( BASH_REMATCH[1] > 1920 || BASH_REMATCH[2] > 1080 )); then
        live=0
        echo "Output ${scaled_output}: live resolution auto: startup patch (depth of field blurs live scenes above 1080p; live_resolution=1 forces live changes)"
    fi
    if [[ $live == auto ]]; then
        live=$("$caps" --live-resolution 2> >(while IFS= read -r line; do
            [[ $line == *MANGOHUD* ]] || printf '%s\n' "$line"; done >&2)) || live=0
        live=${live%$'\r'}
    fi
    [[ $live == 1 ]] || live=0
fi
# Ultrawide and Sharp UI need the startup patch and tell the GPU library the UI's size (BB_UI_RES);
# an eboot.bin without the resolution patches changes sizes live.
start_step ui-res --config "$BB_CONFIG" --live "$live" --output "${scaled_output:-}" --groups "$groups" || true
# Live changes above 1080p: the game is patched to the output's size and the port scales the
# scene below it (BB_GUEST_RES), so the game's post-processing runs at the output size (see
# run.py).
if [[ $live == 1 && ,$groups, == *,resolution,* && -z ${BB_GUEST_RES:-} && $scaled_output =~ ^([0-9]+)x([0-9]+)$ ]] &&
   (( BASH_REMATCH[1] > 1920 && BASH_REMATCH[2] > 1080 &&
      BASH_REMATCH[1] % 8 == 0 && BASH_REMATCH[2] % 8 == 0 )); then
    export BB_GUEST_RES=$scaled_output BB_AUTO_GUEST_RES=1
fi
if [[ -n ${BB_GUEST_RES:-} ]]; then
    export BB_DMEM_MB=${BB_DMEM_MB:-9152}
fi
if [[ $live == 1 && -n ${BB_GUEST_RES:-} ]]; then
    echo "Output ${scaled_output}: live preset changes, the game at ${BB_GUEST_RES}, direct memory ${BB_DMEM_MB} MiB (live_resolution=0: startup patch)"
elif [[ $live == 1 ]]; then
    echo "Output ${scaled_output}: live resolution changes (live_resolution=0: startup patch)"
elif [[ -n ${scaled_output:-} ]]; then
    export BB_RENDER_RES=$scaled_render BB_OUTPUT_RES=$scaled_output BB_AUTO_RENDER_RES=1
    export BB_DMEM_MB=${BB_DMEM_MB:-9152}
    echo "Output ${scaled_output}: scene ${scaled_render}, direct memory ${BB_DMEM_MB} MiB (live_resolution=1: live changes)"
fi
# 4 and 6 GB cards: a texture budget, and at 1080p the scene patched at start (BB_LOW_VRAM=0: off).
start_step low-vram --caps "$caps" --config "$BB_CONFIG" --output "${scaled_output:-}" --groups "$groups" || true
"$PYTHON" scripts/patches.py --out "$out" --fps "$fps" --extra "$extra_patches" --settings "$BB_CONFIG" --game-dir "$game" --render-res "${BB_RENDER_RES:-${BB_GUEST_RES:-}}" --output-res "${BB_OUTPUT_RES:-}" \
    --patches-dir "${BB_PATCHES_DIR:-$data/patches}" --patches-config "${BB_PATCHES_CONFIG:-$data/patches.json}"
# Chosen at every start (run.py frame_pacing): a frame rate changed in the game's menu must not keep
# the old pacing after the in-game restart. One set before the first start is used as given.
if [[ ${BB_AUTO_VBLANK:-} == 1 || -z ${BB_VBLANK_HZ:-} ]]; then
    case $fps in uncap) export BB_VBLANK_HZ=0 ;; 90) export BB_VBLANK_HZ=90 ;; *) export BB_VBLANK_HZ=60 ;; esac
    export BB_AUTO_VBLANK=1
fi
# FSR 4: faster post passes next to the downloaded ones (incremental; tools/fsr4_optimize.sh).
if [[ -z ${BB_PREBUILT:-} && -d fsr4_shaders ]] && command -v spirv-cross >/dev/null; then
    bash tools/fsr4_optimize.sh || echo 'FSR 4: optimized post passes not built' >&2
fi
if [[ -n ${BB_PREBUILT:-} ]]; then
    probe=${BB_PROBE:-bin/bb-probe}
else
    bash build.sh
    probe=out/bb-probe
fi
probe_args=("$out/boot-linked.bin" --content-profile "$out/content.bin" --patches "$out/patches.bin" --app0 "$game" --user "${BB_USER_DIR:-$data/user}" --timeout "${BB_TIMEOUT:-0}" "$@")
if [[ -n ${mod_game:-} ]]; then
    "$probe" "${probe_args[@]}" &
    mod_pid=$!
    trap 'kill -TERM "$mod_pid" 2>/dev/null || true' TERM INT
    mod_status=0
    wait "$mod_pid" || mod_status=$?
    # An interrupted wait must finish the child before removing its mounted view.
    if kill -0 "$mod_pid" 2>/dev/null; then wait "$mod_pid" || mod_status=$?; fi
    exit "$mod_status"
fi
exec "$probe" "${probe_args[@]}"
