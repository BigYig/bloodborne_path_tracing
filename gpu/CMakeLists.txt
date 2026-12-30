# bbport GPU library: shadPS4 video core + shader recompiler + Gnm/VideoOut
# drivers, adapted to the native_probe runtime through shims in shim/.
cmake_minimum_required(VERSION 3.24)
project(bbgpu LANGUAGES C CXX)

# Keep the world editor and local capture tools out of player builds.
set(BB_PT_BUILD "dev" CACHE STRING "Path tracing build (dev or public)")
set_property(CACHE BB_PT_BUILD PROPERTY STRINGS dev public)
if (BB_PT_BUILD STREQUAL "public")
    add_compile_definitions(BB_PT_PUBLIC=1)
    if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        # Keep source paths out of messages compiled into the standalone package.
        get_filename_component(bb_root "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-ffile-prefix-map=${bb_root}=.>")
    endif()
elseif (NOT BB_PT_BUILD STREQUAL "dev")
    message(FATAL_ERROR "BB_PT_BUILD must be dev or public")
endif()
# Optional developer SDK. Player builds and checkouts without an SDK keep their original paths.
set(BB_NRD_SDK "${CMAKE_CURRENT_SOURCE_DIR}/../out/nrd-sdk" CACHE PATH
    "NRD SDK containing Include, Shaders, bin/x64/dxc.exe and NRD.dll")
set(BB_NRD OFF)
if(WIN32 AND BB_PT_BUILD STREQUAL "dev" AND EXISTS "${BB_NRD_SDK}/Include/NRD.h")
    set(BB_NRD ON)
    add_compile_definitions(BB_NRD=1)
    set(NRD_DXC "${BB_NRD_SDK}/bin/x64/dxc.exe")
    foreach(input IN ITEMS "${NRD_DXC}" "${BB_NRD_SDK}/Shaders/NRD.hlsli"
            "${BB_NRD_SDK}/Shaders/NRDConfig.hlsli" "${BB_NRD_SDK}/NRD.dll")
        if(NOT EXISTS "${input}")
            message(FATAL_ERROR "Incomplete NRD SDK, missing ${input}")
        endif()
    endforeach()
    message(STATUS "NRD-SH enabled")
endif()

# SHaRC is a shader-only SDK and can be used without NRD.
set(BB_SHARC_SDK "${CMAKE_CURRENT_SOURCE_DIR}/../out/sharc-sdk" CACHE PATH
    "SHaRC SDK containing the include directory")
set(BB_SHARC OFF)
if(BB_PT_BUILD STREQUAL "dev")
    set(BB_SHARC ON)
    set(SHARC_INCLUDE "${BB_SHARC_SDK}/include")
    set(SHARC_HEADERS "")
    foreach(header IN ITEMS HashGridCommon.h HashGridTypes.h SharcCommon.h
            SharcGlslHelpers.h SharcTypes.h)
        set(input "${SHARC_INCLUDE}/${header}")
        if(NOT EXISTS "${input}" OR IS_DIRECTORY "${input}")
            set(BB_SHARC OFF)
        endif()
        list(APPEND SHARC_HEADERS "${input}")
    endforeach()
    if(BB_SHARC)
        add_compile_definitions(BB_SHARC=1)
        message(STATUS "SHaRC enabled")
    else()
        message(STATUS "SHaRC SDK missing or incomplete, using existing lighting cache")
    endif()
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
# Frame pointers keep the loader's thread dumps (watchdog, SIGUSR2 sampling) walkable.
add_compile_options(-fno-omit-frame-pointer)
if (MINGW)
    # Headers newer libc++ no longer includes transitively (see the file).
    add_compile_options(
        "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include \"${CMAKE_CURRENT_SOURCE_DIR}/mingw_libcxx_compat.h\">")
endif()

# bbport: link-time optimization (BB_LTO, default on) and profile-guided optimization
# (BB_PGO: off, generate = instrumented build writing into BB_PGO_DIR, use = build with that
# profile). Covers bbgpu and the static libraries linked into it. No -march: the same build
# runs on the Steam Deck.
option(BB_LTO "Link-time optimization of bbgpu" ON)
set(BB_PGO "off" CACHE STRING "Profile-guided optimization: off, generate, use")
set(BB_PGO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../pgo" CACHE PATH "Profile directory")
if (BB_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT bb_ipo_ok OUTPUT bb_ipo_error)
    if (bb_ipo_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    else()
        message(WARNING "LTO unavailable: ${bb_ipo_error}")
    endif()
endif()
if (BB_PGO STREQUAL "generate")
    # Atomic counters: the GPU, recording, preparation and copy threads run the same code.
    add_compile_options(-fprofile-generate=${BB_PGO_DIR} -fprofile-update=atomic)
    add_link_options(-fprofile-generate=${BB_PGO_DIR})
    add_compile_definitions(BB_PGO_GENERATE)
elseif (BB_PGO STREQUAL "use")
    # Partial training keeps unprofiled code optimized normally; counters from concurrent
    # threads can be slightly inconsistent (correction). Functions changed since the profile
    # (or built differently for it, bbgpu_init) are compiled without it.
    add_compile_options(-fprofile-use=${BB_PGO_DIR} -fprofile-partial-training
                        -fprofile-correction -Wno-missing-profile -Wno-coverage-mismatch)
endif()

find_package(Vulkan REQUIRED)
find_package(fmt REQUIRED)
find_package(Boost REQUIRED)
# bbport (Windows): MSYS2 has no magic_enum/miniz packages; the submodules are used instead.
find_package(magic_enum QUIET)
if (NOT magic_enum_FOUND)
    add_library(magic_enum INTERFACE)
    add_library(magic_enum::magic_enum ALIAS magic_enum)
    target_include_directories(magic_enum INTERFACE third_party/magic_enum/include
                                                    third_party/magic_enum/include/magic_enum)
endif()
find_package(tsl-robin-map REQUIRED)
find_package(VulkanMemoryAllocator CONFIG QUIET)
if (NOT VulkanMemoryAllocator_FOUND)
    # MSYS2 ships the header (include/vma/vk_mem_alloc.h) without a CMake package.
    find_path(VMA_INCLUDE_DIR vk_mem_alloc.h PATH_SUFFIXES vma REQUIRED)
    add_library(VulkanMemoryAllocator INTERFACE)
    add_library(GPUOpen::VulkanMemoryAllocator ALIAS VulkanMemoryAllocator)
    target_include_directories(VulkanMemoryAllocator INTERFACE ${VMA_INCLUDE_DIR})
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
if (NOT WIN32)
    pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
endif()
find_package(miniz QUIET)
if (NOT miniz_FOUND)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    add_subdirectory(third_party/miniz EXCLUDE_FROM_ALL)
    unset(CMAKE_POLICY_VERSION_MINIMUM)
    add_library(miniz::miniz ALIAS miniz)
endif()
find_package(Zydis REQUIRED)
find_program(GLSLANG_COMPILER NAMES glslang glslangValidator REQUIRED)

set(SIRIT_USE_SYSTEM_SPIRV_HEADERS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/sirit EXCLUDE_FROM_ALL)

# bbport: FSR 3.1 temporal upscaling / frame generation, native Vulkan (MIT, FireBurn/FSR-Vulkan).
set(FFX_VK_PORTABLE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FFX_VK_PORTABLE_BUILD_PROBE OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/fsr-vulkan EXCLUDE_FROM_ALL)

# Host shaders -> headers (same scheme as shadPS4's host_shaders/CMakeLists.txt).
set(SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/shadps4/video_core/host_shaders)
set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_DIR ${SHADER_INCLUDE}/video_core/host_shaders)
set(SHADER_HEADERS "")
# Files the host shaders include (*.glsl, and the *.h shared with C++ such as
# rt_bounce_flags.h): a change rebuilds them all.
file(GLOB HOST_SHADER_INCLUDES CONFIGURE_DEPENDS ${SHADER_SRC}/*.glsl ${SHADER_SRC}/*.h)
list(REMOVE_ITEM HOST_SHADER_INCLUDES "${SHADER_SRC}/rt_sharc.glsl")
function(add_host_shader FILENAME SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    # Only diffuse rays and their cache updates need the source multipliers.
    if (BB_PT_BUILD STREQUAL "dev" AND FILENAME STREQUAL "rt_bounce.comp" AND
        (("TRACE=1" IN_LIST DEFINES AND "PATH=1" IN_LIST DEFINES) OR "CACHE_UPDATE=1" IN_LIST DEFINES))
        list(APPEND DEFINES INDIRECT_LIGHTING=1)
    endif()
    if (FILENAME STREQUAL "rt_bounce.comp" AND
        "FOG_AIR=1" IN_LIST DEFINES)
        list(APPEND DEFINES FOG_AIR_ADAPTIVE=1)
    endif()
    if (FILENAME STREQUAL "rt_bounce.comp" AND
        ("FOG_AIR=1" IN_LIST DEFINES OR "FOG_FLOW=1" IN_LIST DEFINES OR
         "FOG_SHAPE=1" IN_LIST DEFINES))
        list(APPEND DEFINES FOG_DEVICE_COUNTERS=1)
    endif()
    if (SHADER_NAME STREQUAL "rt_bounce_cache_comp")
        list(APPEND DEFINES CACHE_DEVICE_LIVE=1)
    endif()
    if (SHADER_NAME STREQUAL "rt_bounce_path_final_comp" OR
        SHADER_NAME STREQUAL "rt_bounce_particle_volume_comp")
        list(APPEND DEFINES SCENE_LIGHT_COUNTERS=1)
    endif()
    if (FILENAME STREQUAL "rt_bounce.comp" OR SHADER_NAME STREQUAL "rt_foliage_comp")
        list(APPEND DEFINES MANUAL_STATIC_FOLIAGE=1)
    endif()
    if (FILENAME STREQUAL "rt_bounce.comp")
        if (BB_PT_BUILD STREQUAL "dev")
            list(APPEND DEFINES COMBINED_LAMP_CORE=1)
            # Only scattered surface hits read the world grid. Primary lamp lists and the
            # dedicated fog, water and mirror passes keep their existing layout and culling.
            if ("CACHE_UPDATE=1" IN_LIST DEFINES OR
                ("TRACE=1" IN_LIST DEFINES AND "PATH=1" IN_LIST DEFINES AND
                 NOT "PATH_LAMP_MASK=1" IN_LIST DEFINES) OR
                "REFLECT=1" IN_LIST DEFINES OR
                ("REFLECT_FINAL=1" IN_LIST DEFINES AND NOT SHADER_NAME MATCHES "_(fog|air|water|mirror)_"))
                list(APPEND DEFINES SPATIAL_LAMP_GRID=1)
            endif()
        endif()
        # Keep the ordinary frame layout for the dedicated fog, water and mirror passes.
        if ("REFLECT=1" IN_LIST DEFINES OR
            ("REFLECT_FINAL=1" IN_LIST DEFINES AND NOT SHADER_NAME MATCHES "_(fog|air|water|mirror)_") OR
            ("TRACE=1" IN_LIST DEFINES AND "PATH=1" IN_LIST DEFINES AND
             NOT "PATH_CLOSE=1" IN_LIST DEFINES AND NOT "BB_SHARC_UPDATE=1" IN_LIST DEFINES))
            list(APPEND DEFINES REFLECTION_TESTS=1)
        endif()
    endif()
    if (FILENAME STREQUAL "rt_bounce.comp" AND
        "FOG_INTEGRATE=1" IN_LIST DEFINES)
        list(APPEND DEFINES FOG_PARALLEL_FILTER=1)
    endif()
    set(STAGE_ARGS "")
    if ("REFLECTION_RAYGEN=1" IN_LIST DEFINES OR "PATH_RAYGEN=1" IN_LIST DEFINES)
        set(STAGE_ARGS "-S" "rgen")
    endif()
    list(TRANSFORM DEFINES PREPEND "-D")
    set(INCLUDE_ARGS "")
    set(EXTRA_INCLUDES "")
    if(SHADER_NAME STREQUAL "rt_bounce_sharc_update_comp" OR
       SHADER_NAME STREQUAL "rt_bounce_path_sharc_comp" OR
       SHADER_NAME STREQUAL "rt_bounce_path_sharc_probe_comp" OR
       SHADER_NAME STREQUAL "rt_sharc_resolve_comp" OR
       SHADER_NAME MATCHES "^rt_sharc_shared_")
        set(INCLUDE_ARGS "-I${SHARC_INCLUDE}")
        set(EXTRA_INCLUDES "${SHADER_SRC}/rt_sharc.glsl" ${SHARC_HEADERS})
    endif()
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 ${STAGE_ARGS} -o ${OUT} --vn ${SYMBOL} ${DEFINES} ${INCLUDE_ARGS} ${SHADER_SRC}/${FILENAME}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${SHADER_SRC}/${FILENAME} ${HOST_SHADER_INCLUDES} ${EXTRA_INCLUDES} VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()
add_host_shader(color_to_ms_depth.frag color_to_ms_depth_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_msaa_frag SRC_MSAA=1)
add_host_shader(fault_buffer_process.comp fault_buffer_process_comp)
add_host_shader(fs_tri.vert fs_tri_vert)
add_host_shader(fsr.comp fsr_easu_comp SAMPLE_EASU=1)
add_host_shader(fsr.comp fsr_rcas_comp SAMPLE_RCAS=1)
add_host_shader(post_process.frag post_process_frag)
add_host_shader(camera_motion.comp camera_motion_comp)
add_host_shader(upscale_merge.comp upscale_merge_comp)
add_host_shader(upscale_motion_debug.comp upscale_motion_debug_comp)
add_host_shader(upscale_reactive.comp upscale_reactive_comp)
add_host_shader(fsr4vk_prepare.comp fsr4vk_prepare_comp)
add_host_shader(test_fsr411_consume.comp test_fsr411_consume_comp)
add_host_shader(taa.comp taa_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_ldr_comp LDR_OUTPUT=1)
add_host_shader(taa_sharpen.comp taa_sharpen_direct_comp DIRECT_HALF_INPUT=1)
add_host_shader(taa_sharpen.comp taa_sharpen_fused_comp DIRECT_HALF_INPUT=1 LDR_OUTPUT=1 FUSED_LDR_OUTPUT=1)
add_host_shader(buffer_multi_copy.comp buffer_multi_copy_comp)
add_host_shader(indirect_dispatch_guard.comp indirect_dispatch_guard_comp)
add_host_shader(test_indirect_groups.comp test_indirect_groups_comp)
add_host_shader(depth_resample.frag depth_resample_frag)
add_host_shader(depth_resample.frag depth_stencil_resample_frag HAS_STENCIL=1)
add_host_shader(depth_resample.frag depth_stencil_bits_frag STENCIL_BITS=1)
add_host_shader(camera_motion.comp camera_motion_debug_comp DEBUG_OVERLAY=1)
add_host_shader(rt_geometry.comp rt_geometry_comp)
add_host_shader(rt_depth_debug.comp rt_depth_debug_comp)
add_host_shader(rt_foliage.comp rt_foliage_comp)
add_host_shader(rt_foliage.comp rt_foliage_highlight_comp HIGHLIGHT=1)
add_host_shader(rt_alpha_copy.comp rt_alpha_copy_comp)
add_host_shader(rt_albedo_copy.comp rt_albedo_copy_comp)
add_host_shader(rt_fog_scale.comp rt_fog_scale_comp)
add_host_shader(rt_exposure.comp rt_exposure_comp POST_GRADE=1)
add_host_shader(taa_sharpen.comp taa_sharpen_post_comp POST_SHARPEN=1 LDR_OUTPUT=1)
add_host_shader(rt_bounce.comp rt_bounce_temporal_comp TEMPORAL=1)
add_host_shader(rt_bounce.comp rt_bounce_blur_comp BLUR=1)
add_host_shader(rt_bounce.comp rt_bounce_capture_comp CAPTURE=1)
add_host_shader(rt_bounce.comp rt_bounce_eye_comp EYE=1)
add_host_shader(rt_bounce.comp rt_bounce_cache_comp CACHE=1)
add_host_shader(rt_bounce.comp rt_bounce_cache_update_comp CACHE=1 CACHE_UPDATE=1)
add_host_shader(rt_bounce.comp rt_bounce_material_comp MATERIAL=1)
add_host_shader(rt_bounce.comp rt_bounce_reflect_comp REFLECT=1)
add_host_shader(rt_bounce.comp rt_bounce_learn_comp LEARN_ALBEDO=1)
add_host_shader(rt_bounce.comp rt_bounce_reflect_final_comp REFLECT_FINAL=1)
add_host_shader(rt_bounce.comp rt_bounce_mirror_comp REFLECT_FINAL=1 MIRROR=1)
if (BB_PT_BUILD STREQUAL "dev")
    add_host_shader(rt_bounce.comp rt_bounce_water_surface_comp
        REFLECT_FINAL=1 WATER_SURFACE=1 WATER_PRECISE_COLOR=1)
    add_host_shader(rt_water_surface.frag rt_water_color_frag WATER_PRECISE_COLOR=1)
else()
    add_host_shader(rt_bounce.comp rt_bounce_water_surface_comp
        REFLECT_FINAL=1 WATER_SURFACE=1 WATER_TINT_FADE=1)
    add_host_shader(rt_water_surface.frag rt_water_color_frag WATER_TINT_FADE=1)
endif()
add_host_shader(rt_bounce.comp rt_bounce_fog_volume_comp
        REFLECT_FINAL=1 FOG_VOLUME=1 FOG_NEAR_PAIRS=1)
add_host_shader(rt_bounce.comp rt_bounce_fog_shade_comp REFLECT_FINAL=1 FOG_VOLUME=1 FOG_SHADE=1)
add_host_shader(rt_bounce.comp rt_bounce_fog_air_comp REFLECT_FINAL=1 FOG_VOLUME=1 FOG_AIR=1)
add_host_shader(rt_bounce.comp rt_bounce_fog_beams_comp REFLECT_FINAL=1 FOG_VOLUME=1 FOG_BEAMS=1)
add_host_shader(rt_bounce.comp rt_bounce_fog_flow_comp REFLECT_FINAL=1 FOG_VOLUME=1 FOG_FLOW=1)
add_host_shader(rt_bounce.comp rt_bounce_fog_integrate_comp REFLECT_FINAL=1 FOG_INTEGRATE=1)
add_host_shader(rt_bounce.comp rt_bounce_fog_tiles_comp REFLECT_FINAL=1 FOG_TILES=1)
add_host_shader(rt_bounce.comp rt_bounce_fog_apply_comp REFLECT_FINAL=1 FOG_APPLY=1)
add_host_shader(rt_bounce.comp rt_bounce_fog_shape_comp REFLECT_FINAL=1 FOG_SHAPE=1)
add_host_shader(rt_water_surface.frag rt_water_surface_frag)
add_host_shader(rt_water_surface_c308.frag rt_water_surface_c308_frag)
add_host_shader(rt_bounce.comp rt_bounce_sky_comp SKY=1)
add_host_shader(rt_bounce.comp rt_bounce_albedo_debug_comp ALBEDO_DEBUG=1)
add_host_shader(rt_bounce.comp rt_bounce_pre_effects_comp PRE_EFFECTS=1)
add_host_shader(rt_bounce.comp rt_bounce_particle_volume_comp PARTICLE_VOLUME=1)
add_host_shader(rt_bounce.comp rt_bounce_path_comp TRACE=1 PATH=1 NO_PROBES=1)
if (BB_PT_BUILD STREQUAL "dev")
    # Only the editor needs to trace a selected pixel.
    add_host_shader(rt_bounce.comp rt_bounce_path_probe_comp TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1)
endif()
add_host_shader(rt_bounce.comp rt_bounce_path_timing_comp TRACE=1 PATH=1 PATH_TIMING=1)
add_host_shader(rt_bounce.comp rt_bounce_path_span_comp TRACE=1 PATH=1 PATH_SPAN=1)
add_host_shader(rt_bounce.comp rt_bounce_path_cost_comp TRACE=1 PATH=1 PATH_COST=1)
add_host_shader(rt_bounce.comp rt_bounce_path_nobounce_comp TRACE=1 PATH=1 PATH_FORCE_TEST=1)
add_host_shader(rt_bounce.comp rt_bounce_path_nodirect_comp TRACE=1 PATH=1 PATH_FORCE_TEST=2)
add_host_shader(rt_bounce.comp rt_bounce_path_close_comp TRACE=1 PATH=1 PATH_CLOSE=1)
add_host_shader(rt_bounce.comp rt_bounce_path_temporal_comp TEMPORAL=1 PATH=1)
add_host_shader(rt_bounce.comp rt_bounce_path_filter_comp BLUR=1 PATH=1)
add_host_shader(rt_bounce.comp rt_bounce_path_final_comp FINAL=1 PATH=1)
add_host_shader(rt_rr_guides.comp rt_rr_guides_comp)
add_host_shader(rt_rr_water.comp rt_rr_water_comp)
add_host_shader(rt_baked.comp rt_baked_sample_comp SAMPLE=1)
add_host_shader(rt_baked.comp rt_baked_edit_comp EDIT=1)
add_host_shader(rt_baked.comp rt_baked_scan_comp SCAN=1)
# Frame generation (vk_frame_generation.cpp): its depth input and the UI over generated frames.
add_host_shader(frame_gen_inputs.comp frame_gen_inputs_comp)
add_host_shader(frame_gen_ui.comp frame_gen_ui_comp)
add_host_shader(frame_gen_fused_ui.comp frame_gen_fused_ui_comp)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
# The RR path and both reflection passes share the rough-cell proposal.
add_host_shader(rt_bounce.comp rt_bounce_path_lobe_comp TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1)
add_host_shader(rt_bounce.comp rt_bounce_reflect_lobe_comp REFLECT=1 RR_LOBE=1)
add_host_shader(rt_bounce.comp rt_bounce_reflect_final_lobe_comp REFLECT_FINAL=1 RR_LOBE=1)
# Build expanded and sharp sampling alongside the original RR fallback.
add_host_shader(rt_bounce.comp rt_bounce_path_lobe_expanded_comp
    TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 RR_EXPANDED_LOBE=1)
add_host_shader(rt_bounce.comp rt_bounce_path_lobe_fast_expanded_comp
    TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 RR_LOBE_FAST_TRACE=1 RR_EXPANDED_LOBE=1)
set(sharp_trace TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 RR_EXPANDED_LOBE=1 RR_SHARP_LOBE=1)
add_host_shader(rt_bounce.comp rt_bounce_sharp_trace_comp ${sharp_trace})
add_host_shader(rt_bounce.comp rt_bounce_sharp_fast_comp ${sharp_trace} RR_LOBE_FAST_TRACE=1)
# Later bounces share their hit data with the close pass. Weak-path termination is developer only.
set(later_close TRACE=1 PATH=1)
if (BB_PT_BUILD STREQUAL "dev")
    list(APPEND later_close RR_ROULETTE=1)
endif()
list(APPEND later_close RR_LATER_LOBES=1)
set(later_trace ${later_close} NO_PROBES=1 RR_LOBE=1 RR_EXPANDED_LOBE=1)
add_host_shader(rt_bounce.comp rt_bounce_later_close_comp ${later_close} PATH_CLOSE=1)
add_host_shader(rt_bounce.comp rt_bounce_later_trace_comp ${later_trace})
add_host_shader(rt_bounce.comp rt_bounce_later_fast_comp ${later_trace} RR_LOBE_FAST_TRACE=1)
add_host_shader(rt_bounce.comp rt_bounce_reflect_lobe_expanded_comp REFLECT=1 RR_LOBE=1 RR_EXPANDED_LOBE=1)
add_host_shader(rt_bounce.comp rt_bounce_reflect_final_lobe_expanded_comp
    REFLECT_FINAL=1 RR_LOBE=1 RR_EXPANDED_LOBE=1)
# Ray generation uses compute lamp lists and publishes trace counters in a separate pass.
add_host_shader(rt_bounce.comp rt_bounce_path_lamp_mask_comp
    TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 RR_LOBE_FAST_TRACE=1 PATH_LAMP_MASK=1)
add_host_shader(rt_bounce.comp rt_bounce_path_lamp_mask_full_comp
    TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 PATH_LAMP_MASK=1 PATH_FULL_RATE=1)
add_host_shader(rt_path_stats.comp rt_path_stats_comp)
add_host_shader(rt_bounce.comp rt_bounce_path_raygen_expanded_comp
    TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 RR_LOBE_FAST_TRACE=1 PATH_RAYGEN=1 RR_EXPANDED_LOBE=1)
add_host_shader(rt_bounce.comp rt_bounce_path_raygen_full_expanded_comp
    TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 PATH_RAYGEN=1 PATH_FULL_RATE=1 RR_EXPANDED_LOBE=1)
add_host_shader(rt_bounce.comp rt_bounce_sharp_raygen_comp
    ${sharp_trace} RR_LOBE_FAST_TRACE=1 PATH_RAYGEN=1)
add_host_shader(rt_bounce.comp rt_bounce_sharp_full_raygen_comp
    ${sharp_trace} PATH_FULL_RATE=1 PATH_RAYGEN=1)
add_host_shader(rt_bounce.comp rt_bounce_later_raygen_comp
    ${later_trace} RR_LOBE_FAST_TRACE=1 PATH_RAYGEN=1)
add_host_shader(rt_bounce.comp rt_bounce_later_full_raygen_comp
    ${later_trace} PATH_RAYGEN=1 PATH_FULL_RATE=1)
if (BB_PT_BUILD STREQUAL "dev")
    # Use the same leaf-lighting experiment for fast compute and ray generation.
    add_host_shader(rt_bounce.comp rt_bounce_leaf_fast_comp
        ${later_trace} RR_LOBE_FAST_TRACE=1 RR_LEAF_DIRECT=1)
    add_host_shader(rt_bounce.comp rt_bounce_leaf_raygen_comp
        ${later_trace} RR_LOBE_FAST_TRACE=1 PATH_RAYGEN=1 RR_LEAF_DIRECT=1)
    # Compile both combinations so the compute fallback runs the same material evaluation.
    set(direct_trace ${later_trace} RR_LOBE_FAST_TRACE=1 RR_DIRECT_MATERIALS=1)
    add_host_shader(rt_bounce.comp rt_bounce_direct_fast_comp ${direct_trace})
    add_host_shader(rt_bounce.comp rt_bounce_direct_raygen_comp ${direct_trace} PATH_RAYGEN=1)
    add_host_shader(rt_bounce.comp rt_bounce_direct_leaf_fast_comp ${direct_trace} RR_LEAF_DIRECT=1)
    add_host_shader(rt_bounce.comp rt_bounce_direct_leaf_raygen_comp
        ${direct_trace} PATH_RAYGEN=1 RR_LEAF_DIRECT=1)
    # Omit probe statistics in the developer fog variant when no probe is active.
    add_host_shader(rt_bounce.comp rt_bounce_lean_fog_volume_comp
        REFLECT_FINAL=1 FOG_VOLUME=1 FOG_NEAR_PAIRS=1 FOG_SKIP_PROBE=1)
    # Keep the extra moon shadow query out of the normal trace pipeline.
    add_host_shader(rt_bounce.comp rt_bounce_path_solid_moon_comp TRACE=1 PATH=1 NO_PROBES=1 SOLID_MOON_FIRST=1)
    # Only the developer Standard trace consumes precomputed transparent cells.
    add_host_shader(rt_cutout_mask.comp rt_cutout_mask_comp)
    add_host_shader(rt_bounce.comp rt_bounce_path_cutout_comp TRACE=1 PATH=1 NO_PROBES=1 CUTOUT_MASK=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_cutout_moon_comp TRACE=1 PATH=1 NO_PROBES=1 CUTOUT_MASK=1 SOLID_MOON_FIRST=1)
    # RR sampling variants work without the optional NRD SDK.
    add_host_shader(rt_bounce.comp rt_bounce_path_r2_comp TRACE=1 PATH=1 NO_PROBES=1 R2_SAMPLING=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_r2_probe_comp TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 R2_SAMPLING=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_rr_adaptive_comp TRACE=1 PATH=1 NO_PROBES=1 RR_ADAPTIVE=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_rr_adaptive_probe_comp TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 RR_ADAPTIVE=1)
    add_host_shader(rt_bounce.comp rt_bounce_sampling_history_comp PATH=1 SAMPLING_HISTORY=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_lobe_probe_comp TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 RR_LOBE=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_lobe_fast_comp
        TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 RR_LOBE_FAST_TRACE=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_raygen_comp
        TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 RR_LOBE_FAST_TRACE=1 PATH_RAYGEN=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_ser_comp
        TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 RR_LOBE_FAST_TRACE=1 PATH_RAYGEN=1 ENTRY_REORDER=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_lobe_probe_expanded_comp
        TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 RR_LOBE=1 RR_EXPANDED_LOBE=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_raygen_full_comp
        TRACE=1 PATH=1 NO_PROBES=1 RR_LOBE=1 PATH_RAYGEN=1 PATH_FULL_RATE=1)
    # Keep manual probes on the same later-bounce sampling path as the regular trace.
    add_host_shader(rt_bounce.comp rt_bounce_later_probe_comp
        ${later_close} SKY_ESCAPE_PROBE=1 RR_LOBE=1 RR_EXPANDED_LOBE=1)
    add_host_shader(rt_bounce.comp rt_bounce_reflect_share_comp
        REFLECT=1 RR_LOBE=1 RR_EXPANDED_LOBE=1 RR_SHARE_CELL_RAY=1)
    # Compare static material evaluation independently in the regular and sharp passes.
    add_host_shader(rt_bounce.comp rt_bounce_reflect_direct_comp
        REFLECT=1 RR_LOBE=1 RR_EXPANDED_LOBE=1 RR_DIRECT_MATERIALS=1)
    add_host_shader(rt_bounce.comp rt_bounce_reflect_final_direct_comp
        REFLECT_FINAL=1 RR_LOBE=1 RR_EXPANDED_LOBE=1 RR_DIRECT_MATERIALS=1)
    add_host_shader(rt_bounce.comp rt_bounce_reflect_rough_comp
        REFLECT=1 RR_LOBE=1 RR_EXPANDED_LOBE=1 RR_DIRECT_MATERIALS=1 RR_ROUGH_ESTIMATE=1)
    # Compare the two reflection dispatches with the same inline queries in ray generation.
    add_host_shader(rt_bounce.comp rt_bounce_reflect_raygen_comp
        REFLECT=1 RR_LOBE=1 REFLECTION_RAYGEN=1)
    # Keep the subgroup-free reordering experiment available only in dev builds.
    add_host_shader(rt_bounce.comp rt_bounce_reflect_ser_comp
        REFLECT=1 RR_LOBE=1 REFLECTION_RAYGEN=1 REFLECTION_SER=1)
    # Both denoisers use the same first-hit reservoirs. Only NRD consumes the selected guide.
    add_host_shader(rt_bounce.comp rt_bounce_path_restir_comp TRACE=1 PATH=1 NO_PROBES=1 NRD_GUIDES=1 RESTIR_GI=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_restir_probe_comp TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 NRD_GUIDES=1 RESTIR_GI=1)
endif()
if(BB_SHARC)
    # The sparse cache updates and queries share the developer Standard path.
    add_host_shader(rt_bounce.comp rt_bounce_sharc_update_comp
        TRACE=1 PATH=1 NO_PROBES=1 BB_SHARC_UPDATE=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_sharc_comp
        TRACE=1 PATH=1 NO_PROBES=1 BB_SHARC_QUERY=1)
    # Retain sky-escape probes when the path queries SHaRC.
    add_host_shader(rt_bounce.comp rt_bounce_path_sharc_probe_comp
        TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 BB_SHARC_QUERY=1)
    add_host_shader(rt_sharc_resolve.comp rt_sharc_resolve_comp)

    # Build the shared cache variants for the extended lighting comparison.
    add_host_shader(rt_bounce.comp rt_sharc_shared_update_comp
        TRACE=1 PATH=1 NO_PROBES=1 BB_SHARC_UPDATE=1 BB_SHARC_SHARED=1)
    add_host_shader(rt_sharc_resolve.comp rt_sharc_shared_resolve_comp BB_SHARC_SHARED=1)
    add_host_shader(rt_bounce.comp rt_sharc_shared_path_comp
        TRACE=1 PATH=1 NO_PROBES=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1)
    add_host_shader(rt_bounce.comp rt_sharc_shared_path_probe_comp
        TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1)
    # Compare the early lookup using the same shared cache and probe modes.
    add_host_shader(rt_bounce.comp rt_sharc_shared_early_comp
        TRACE=1 PATH=1 NO_PROBES=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1 BB_SHARC_EARLY=1)
    add_host_shader(rt_bounce.comp rt_sharc_shared_early_probe_comp
        TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1 BB_SHARC_EARLY=1)
    add_host_shader(rt_bounce.comp rt_sharc_shared_close_comp
        TRACE=1 PATH=1 PATH_CLOSE=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1)
    add_host_shader(rt_bounce.comp rt_sharc_shared_reflect_comp
        REFLECT=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1)
    add_host_shader(rt_bounce.comp rt_sharc_shared_final_comp
        REFLECT_FINAL=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1)
    add_host_shader(rt_bounce.comp rt_sharc_shared_mirror_comp
        REFLECT_FINAL=1 MIRROR=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1)
    add_host_shader(rt_bounce.comp rt_sharc_shared_water_comp
        REFLECT_FINAL=1 WATER_SURFACE=1 WATER_PRECISE_COLOR=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1)
    add_host_shader(rt_bounce.comp rt_sharc_shared_air_comp
        REFLECT_FINAL=1 FOG_VOLUME=1 FOG_AIR=1 BB_SHARC_QUERY=1 BB_SHARC_SHARED=1)
endif()
if(BB_NRD)
    # NRD needs a first-hit guide for all sampling modes.
    add_host_shader(rt_bounce.comp rt_bounce_path_nrd_comp TRACE=1 PATH=1 NO_PROBES=1 NRD_GUIDES=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_nrd_probe_comp TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 NRD_GUIDES=1)
    # Prior diffuse history is sampled only in these optional first-bounce shaders.
    add_host_shader(rt_bounce.comp rt_bounce_path_nrd_adaptive_comp TRACE=1 PATH=1 NO_PROBES=1 NRD_GUIDES=1 NRD_ADAPTIVE=1)
    add_host_shader(rt_bounce.comp rt_bounce_path_nrd_adaptive_probe_comp TRACE=1 PATH=1 SKY_ESCAPE_PROBE=1 NRD_GUIDES=1 NRD_ADAPTIVE=1)
    # Reflection variants share binding 72. Only these two see the extra per-cell records.
    add_host_shader(rt_bounce.comp rt_bounce_reflect_nrd_comp REFLECT=1 NRD_REFLECT=1)
    add_host_shader(rt_bounce.comp rt_bounce_reflect_final_nrd_comp REFLECT_FINAL=1 NRD_REFLECT=1)
    foreach(pass IN ITEMS prepare resolve spec_prepare spec_resolve)
        set(out "${SHADER_DIR}/rt_nrd_${pass}_comp.h")
        string(TOUPPER "${pass}" mode)
        add_custom_command(OUTPUT "${out}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${SHADER_DIR}"
            COMMAND "${NRD_DXC}" -spirv -fspv-target-env=vulkan1.3 -fvk-use-dx-layout
                -T cs_6_2 -E main -O3 "-DNRD_${mode}=1" -I "${BB_NRD_SDK}/Shaders"
                -Vn "RT_NRD_${mode}_COMP" -Fh "${out}" "${SHADER_SRC}/rt_nrd.hlsl"
            DEPENDS "${SHADER_SRC}/rt_nrd.hlsl" "${BB_NRD_SDK}/Shaders/NRD.hlsli"
                "${BB_NRD_SDK}/Shaders/NRDConfig.hlsli" "${NRD_DXC}" VERBATIM)
        list(APPEND SHADER_HEADERS "${out}")
    endforeach()
endif()
add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS})

file(GLOB_RECURSE VIDEO_CORE CONFIGURE_DEPENDS shadps4/video_core/*.cpp)
file(GLOB_RECURSE RECOMPILER CONFIGURE_DEPENDS shadps4/shader_recompiler/*.cpp)
list(FILTER VIDEO_CORE EXCLUDE REGEX "renderdoc\\.cpp$")

# bbport: the shader build, a fingerprint of the sources that decide what the pipeline cache
# holds (the recompiler, the registers it reads, the pipeline keys and their serialization).
# The cache keeps it and is rebuilt when another build wrote it (vk_pipeline_serialization.cpp).
# Line ends do not count, so a checkout with CRLF gives the same build as one with LF.
file(GLOB_RECURSE BB_SHADER_BUILD_SOURCES CONFIGURE_DEPENDS
    shadps4/shader_recompiler/*
    shadps4/video_core/amdgpu/regs*.h shadps4/video_core/amdgpu/pixel_format.h
    shadps4/video_core/amdgpu/resource.h
    shadps4/video_core/renderer_vulkan/vk_pipeline_*.cpp shadps4/video_core/renderer_vulkan/vk_pipeline_*.h
    shadps4/video_core/renderer_vulkan/vk_graphics_pipeline.*
    shadps4/video_core/renderer_vulkan/vk_compute_pipeline.*
    shadps4/video_core/renderer_vulkan/vk_shader_util.*
    shadps4/common/serdes.h)
list(SORT BB_SHADER_BUILD_SOURCES)
set(BB_SHADER_BUILD_HASHES "")
foreach(source IN LISTS BB_SHADER_BUILD_SOURCES)
    file(READ "${source}" content)
    string(REPLACE "\r" "" content "${content}")
    file(RELATIVE_PATH name "${CMAKE_CURRENT_SOURCE_DIR}" "${source}")
    string(SHA256 hash "${name}\n${content}")
    string(APPEND BB_SHADER_BUILD_HASHES "${hash}\n")
endforeach()
string(SHA256 BB_SHADER_BUILD "${BB_SHADER_BUILD_HASHES}")
string(SUBSTRING "${BB_SHADER_BUILD}" 0 16 BB_SHADER_BUILD)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${BB_SHADER_BUILD_SOURCES})
file(CONFIGURE OUTPUT "${SHADER_INCLUDE}/video_core/shader_build.h"
    CONTENT "#pragma once\n#define BB_SHADER_BUILD \"@BB_SHADER_BUILD@\"\n" @ONLY)
list(LENGTH BB_SHADER_BUILD_SOURCES count)
message(STATUS "Shader build ${BB_SHADER_BUILD} (from ${count} sources)")
set(COMMON
    shadps4/common/decoder.cpp shadps4/common/error.cpp
    shadps4/common/io_file.cpp shadps4/common/native_clock.cpp shadps4/common/number_utils.cpp
    shadps4/common/path_util.cpp shadps4/common/rdtsc.cpp shadps4/common/spin_lock.cpp shadps4/common/recursive_lock.cpp
    shadps4/common/string_util.cpp shadps4/common/thread.cpp shadps4/common/signal_context.cpp
    shim/common/logging/log.cpp)
file(GLOB AVPLAYER CONFIGURE_DEPENDS shadps4/core/libraries/avplayer/*.cpp)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
file(GLOB SHIM_SOURCES CONFIGURE_DEPENDS shim/*.cpp shim/*/*.cpp)
# Windows: a DLL cannot leave the runtime_* symbols for bb-probe.exe to resolve, so the
# library is static there and linked into the executable.
if (WIN32)
    set(BBGPU_KIND STATIC)
else()
    set(BBGPU_KIND SHARED)
endif()
add_library(bbgpu ${BBGPU_KIND} ${VIDEO_CORE} ${RECOMPILER} ${COMMON} ${SHIM_SOURCES}
    shadps4/core/libraries/gnmdriver/gnmdriver.cpp
    shadps4/core/libraries/videoout/driver.cpp shadps4/core/libraries/videoout/video_out.cpp
    shadps4/core/libraries/kernel/equeue.cpp ${AVPLAYER}
    shadps4/core/libraries/videodec/video_utils.cpp)
add_dependencies(bbgpu host_shaders)
if(BB_NRD)
    target_include_directories(bbgpu PRIVATE "${BB_NRD_SDK}/Include")
endif()
# bbport online: shadPS4 v.0.20.0's network, NP and shadNet sources (bbnet/vendor/shadps4,
# 529ceb3, with bbnet/vendor-changes.diff), as Awaken (Awakenchan/BloodBorneButPc) put them together.
# See bbnet/SHADNET-PORT.md.
find_package(Protobuf CONFIG REQUIRED)
set(BBNET_VENDOR "${CMAKE_CURRENT_SOURCE_DIR}/bbnet/vendor/shadps4")
set(SHADNET_PROTO_OUT "${CMAKE_CURRENT_BINARY_DIR}/shadnet_proto_gen")
file(MAKE_DIRECTORY "${SHADNET_PROTO_OUT}")
add_custom_command(
    OUTPUT "${SHADNET_PROTO_OUT}/shadnet.pb.cc" "${SHADNET_PROTO_OUT}/shadnet.pb.h"
    COMMAND protobuf::protoc "--proto_path=${BBNET_VENDOR}/shadnet"
            "--cpp_out=${SHADNET_PROTO_OUT}" "${BBNET_VENDOR}/shadnet/shadnet.proto"
    DEPENDS "${BBNET_VENDOR}/shadnet/shadnet.proto")
file(GLOB_RECURSE BBNET_SOURCES CONFIGURE_DEPENDS
    bbnet/vendor/shadps4/core/libraries/net/*.cpp bbnet/vendor/shadps4/core/libraries/network/*.cpp
    bbnet/vendor/shadps4/core/libraries/np/*.cpp bbnet/vendor/shadps4/core/net/*.cpp
    bbnet/vendor/shadps4/shadnet/*.cpp)
# Trophies, commerce and the profile and Facebook dialogs stay in the C runtime.
list(FILTER BBNET_SOURCES EXCLUDE REGEX
    "np_trophy|trophy_ui|np_sns_facebook_dialog|np_profile_dialog/|np_commerce/")
find_package(nlohmann_json CONFIG REQUIRED)
add_library(bbnet STATIC ${BBNET_SOURCES} "${SHADNET_PROTO_OUT}/shadnet.pb.cc"
    bbnet/bbnet_glue.cpp)
target_include_directories(bbnet PRIVATE bbnet/include bbnet shim "${BBNET_VENDOR}"
    "${BBNET_VENDOR}/shadnet" shadps4 "${SHADNET_PROTO_OUT}" third_party/imgui third_party/httplib)
target_link_libraries(bbnet PRIVATE nlohmann_json::nlohmann_json)
# HTTPS (the community game server only speaks TLS) and gzip replies in cpp-httplib.
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
target_compile_definitions(bbnet PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT CPPHTTPLIB_ZLIB_SUPPORT)
# OpenSSL verifies the server's chain (with the Windows ROOT and CA stores) and the host name.
# cpp-httplib's second check on Windows rebuilt the chain from the leaf alone and could pick an
# expired cross-signed "ISRG Root X2" from the user's intermediate store: "SSL server
# verification failed" (error 10) on some PCs.
target_compile_definitions(bbnet PRIVATE CPPHTTPLIB_DISABLE_WINDOWS_AUTOMATIC_ROOT_CERTIFICATES_UPDATE)
target_link_libraries(bbnet PRIVATE OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB)
# The ISRG roots the port carries and Windows' check of the server's whole chain (windows_trust.h)
add_executable(windows-trust-test EXCLUDE_FROM_ALL ../tests/test_windows_trust.cpp)
target_include_directories(windows-trust-test PRIVATE bbnet/include third_party/httplib)
target_compile_definitions(windows-trust-test PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT
    CPPHTTPLIB_DISABLE_WINDOWS_AUTOMATIC_ROOT_CERTIFICATES_UPDATE)
target_compile_options(windows-trust-test PRIVATE -UNDEBUG)
target_link_libraries(windows-trust-test PRIVATE OpenSSL::SSL OpenSSL::Crypto)
if (WIN32)
    target_link_libraries(windows-trust-test PRIVATE crypt32 ws2_32)
endif()
# UPnP (net_upnp.cpp) on every system: static on Windows, the system's library on Linux.
find_path(MINIUPNPC_INCLUDE miniupnpc.h PATH_SUFFIXES miniupnpc REQUIRED)
target_include_directories(bbnet PRIVATE "${MINIUPNPC_INCLUDE}")
if (WIN32)
    target_sources(bbnet PRIVATE third_party/wepoll/wepoll.c)
    target_include_directories(bbnet PRIVATE third_party/wepoll)
    find_library(MINIUPNPC_LIBRARY NAMES libminiupnpc.a miniupnpc REQUIRED)
    target_compile_definitions(bbnet PRIVATE MINIUPNP_STATICLIB)
else()
    find_library(MINIUPNPC_LIBRARY NAMES miniupnpc REQUIRED)
endif()
target_link_libraries(bbnet PRIVATE "${MINIUPNPC_LIBRARY}")
target_compile_definitions(bbnet PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_options(bbnet PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers)
target_link_libraries(bbnet PUBLIC Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum
    protobuf::libprotobuf)
if (WIN32)
    target_compile_definitions(bbnet PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(bbnet PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-include ${CMAKE_CURRENT_SOURCE_DIR}/bbnet/include/bb_win_compat.h>)
    target_link_libraries(bbnet PUBLIC ws2_32 iphlpapi bcrypt crypt32)
endif()
target_link_libraries(bbgpu PUBLIC bbnet)
# In-game settings menu: Dear ImGui (third_party/imgui, MIT) with its Vulkan backend, and an
# embedded Cyrillic font (third_party/fonts).
target_sources(bbgpu PRIVATE third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp)
target_include_directories(bbgpu PRIVATE third_party/imgui third_party/imgui/backends)
target_compile_definitions(bbgpu PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES
    BB_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf")
set_source_files_properties(shim/bbport_overlay.cpp PROPERTIES
    OBJECT_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf)
target_include_directories(bbgpu PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include third_party/half/include)
target_compile_definitions(bbgpu PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_options(bbgpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers)
# Runtime symbols (runtime_memory_*, runtime_process_*) resolve against bb-probe.
if (NOT WIN32)
    target_link_options(bbgpu PRIVATE -Wl,--allow-shlib-undefined)
endif()
target_link_libraries(bbgpu PRIVATE ffx-vulkan::portable ffx-vulkan::fsr4-v07-vulkan
    ffx-vulkan::fsr3-vk-framegeneration-3.1.6)
target_link_libraries(bbgpu PUBLIC Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum
    tsl::robin_map GPUOpen::VulkanMemoryAllocator PkgConfig::XXHASH PkgConfig::SDL3 PkgConfig::FFMPEG miniz::miniz Zydis::Zydis sirit)
if (WIN32)
    # Guest code is entered with the System V ABI; NOMINMAX/WIN32_LEAN_AND_MEAN keep
    # <windows.h> out of the way of std::min/max and the Vulkan/SDL headers.
    target_compile_definitions(bbgpu PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN VK_USE_PLATFORM_WIN32_KHR)
    target_sources(bbgpu PRIVATE fsr411_dx12/native_fsr411.cpp fsr411_dx12/fsr411_support.cpp)
    # SDK 2.4 headers only for upscaling TUs: keep FG's existing SDK headers intact.
    set(FSR24_INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/fsr24/sdk/api/include;${CMAKE_CURRENT_SOURCE_DIR}/fsr24/sdk/upscalers/include")
    set_source_files_properties(fsr411_dx12/native_fsr411.cpp fsr411_dx12/fsr411_support.cpp
        shadps4/video_core/renderer_vulkan/vk_instance.cpp
        shadps4/video_core/renderer_vulkan/vk_fsr412_driver.cpp ../tools/fsr411_capabilities.cpp
        PROPERTIES INCLUDE_DIRECTORIES "${FSR24_INCLUDES}")
    set_source_files_properties(shadps4/video_core/renderer_vulkan/vk_instance.cpp
        shadps4/video_core/renderer_vulkan/vk_fsr412_driver.cpp
        PROPERTIES COMPILE_DEFINITIONS _WINDOWS)
    # AMD's runtime loader checks MSBuild's _WINDOWS macro, not MinGW's _WIN32.
    set_source_files_properties(fsr411_dx12/native_fsr411.cpp PROPERTIES COMPILE_DEFINITIONS _WINDOWS)
    set_source_files_properties(fsr411_dx12/fsr411_support.cpp PROPERTIES COMPILE_DEFINITIONS _WINDOWS)
    target_include_directories(bbgpu PRIVATE fsr411_dx12 fsr411_dx12/sdk/api/include fsr411_dx12/sdk/upscalers/include)
    target_compile_options(bbgpu PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/shim/bb_win_compat.h)
    target_include_directories(bbgpu PRIVATE third_party/xbyak)
    target_link_libraries(bbgpu PUBLIC Vulkan::Vulkan ws2_32 bcrypt ntdll synchronization winmm d3d12 dxgi dxguid)
else()
    target_link_libraries(bbgpu PUBLIC PkgConfig::X11)
endif()

# bbport (Windows): bbgpu is a static library there, so the loader and the HLE runtime are
# linked here, where CMake knows its dependencies (build.sh builds them with ninja).
if (WIN32)
    enable_language(RC)
    file(GLOB BB_RUNTIME CONFIGURE_DEPENDS ../src/runtime*.c)
    file(GLOB BB_ATRAC9 CONFIGURE_DEPENDS ../third_party/LibAtrac9/C/src/*.c)
    add_library(atrac9 STATIC ${BB_ATRAC9})
    target_compile_options(atrac9 PRIVATE -w)
    set_target_properties(atrac9 PROPERTIES C_STANDARD 99 INTERPROCEDURAL_OPTIMIZATION OFF)
    # Offline Chalice Glyphs (docs/LOCAL_CHALICE.md).
    set(BB_LOCAL_CHALICE ../src/local_chalice.cpp ../src/lc_desc.cpp ../src/lc_platform.cpp ../src/offline_slot.cpp)
    add_executable(bb-probe ../src/probe.c ${BB_RUNTIME} ../src/compat_win.c ../src/vulkan_smoke.c
        ${BB_LOCAL_CHALICE} ../packaging/windows/bb-probe.rc)
    # The overlay's GPU usage comes from Windows' GPU Engine counters (pdh), the CPU name from the
    # registry (advapi32).
    target_link_libraries(bbgpu INTERFACE pdh advapi32)
    if(BB_NRD)
        # The optional runtime is loaded beside the executable, including direct build-tree runs.
        add_custom_target(bb_nrd_runtime
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${BB_NRD_SDK}/NRD.dll"
                "${CMAKE_CURRENT_BINARY_DIR}/NRD.dll" VERBATIM)
        add_dependencies(bb-probe bb_nrd_runtime)
    endif()
    set_target_properties(bb-probe PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(bb-probe PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Werror>)
    # Clang 23 added -Wunused-but-set-global (on with -Wall): the runtime keeps a few
    # set-only state flags (e.g. common_initialized), so it stays a warning there.
    include(CheckCCompilerFlag)
    check_c_compiler_flag(-Wno-error=unused-but-set-global BB_HAS_UNUSED_SET_GLOBAL)
    if (BB_HAS_UNUSED_SET_GLOBAL)
        target_compile_options(bb-probe PRIVATE
            $<$<COMPILE_LANGUAGE:C>:-Wno-error=unused-but-set-global>)
    endif()
    target_include_directories(bb-probe PRIVATE .. ../src)
    target_link_libraries(bb-probe PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
    add_executable(fsr411-compare EXCLUDE_FROM_ALL ../tests/test_fsr411_compare.cpp ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(fsr411-compare PRIVATE .. ../src shim shadps4 third_party/gcn/include)
    target_link_libraries(fsr411-compare PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
    target_include_directories(fsr411-compare PRIVATE ${SHADER_INCLUDE})
    add_dependencies(fsr411-compare host_shaders)
    # The runtime's own tests (tests/test_runtime.py runs them; build.sh --test on Linux):
    # ninja -C out/gpu runtime-test, then copy out/gpu/runtime-test.exe to out/.
    add_executable(runtime-test EXCLUDE_FROM_ALL ../tests/test_runtime.c ${BB_RUNTIME} ../src/compat_win.c)
    set_target_properties(runtime-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(runtime-test PRIVATE -UNDEBUG) # the checks are assert()s
    target_include_directories(runtime-test PRIVATE .. ../src)
    target_link_libraries(runtime-test PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
    target_link_options(runtime-test PRIVATE -Wl,--disable-high-entropy-va)
    add_executable(object-motion-cache-test EXCLUDE_FROM_ALL ../tests/test_object_motion_cache.cpp
        ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(object-motion-cache-test PRIVATE .. ../src shim shadps4 third_party/gcn/include)
    target_link_libraries(object-motion-cache-test PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
    # The PS4 range (64 GiB - 1 TiB) must stay free: no high-entropy ASLR for heaps and stacks.
    # The guest main thread runs on the process stack: 16 MiB, committed (no stack probes).
    target_link_options(bb-probe PRIVATE -Wl,--disable-high-entropy-va "SHELL:-Xlinker --stack -Xlinker 16777216,16777216")
    add_executable(bb-gpu-capabilities ../tools/gpu_capabilities.c ../tools/fsr411_capabilities.cpp
        fsr411_dx12/fsr411_support.cpp ../packaging/windows/bb-gpu-capabilities.rc)
    target_compile_definitions(bb-gpu-capabilities PRIVATE _WINDOWS)
    target_include_directories(bb-gpu-capabilities PRIVATE shim fsr411_dx12
        fsr411_dx12/sdk/api/include fsr411_dx12/sdk/upscalers/include)
    target_compile_definitions(bb-gpu-capabilities PRIVATE NOMINMAX)
    add_executable(fsr24-api-test EXCLUDE_FROM_ALL ../tests/test_fsr24_api.cpp)
    target_include_directories(fsr24-api-test PRIVATE fsr411_dx12 ${FSR24_INCLUDES})
    target_compile_definitions(fsr24-api-test PRIVATE _WINDOWS NOMINMAX)
    target_compile_options(fsr24-api-test PRIVATE -UNDEBUG)
    add_executable(fsr24-vulkan-features-test EXCLUDE_FROM_ALL ../tests/test_fsr24_vulkan_features.cpp)
    target_include_directories(fsr24-vulkan-features-test PRIVATE fsr411_dx12)
    target_compile_options(fsr24-vulkan-features-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    add_executable(fsr-support-cache-test EXCLUDE_FROM_ALL ../tests/test_fsr_support_cache.cpp)
    target_include_directories(fsr-support-cache-test PRIVATE shadps4)
    target_compile_options(fsr-support-cache-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_link_libraries(fsr-support-cache-test PRIVATE -pthread)
    add_executable(fsr4-preferences-test EXCLUDE_FROM_ALL ../tests/test_fsr4_preferences.cpp shim/bbport_settings.cpp)
    target_include_directories(fsr4-preferences-test PRIVATE shim)
    target_compile_options(fsr4-preferences-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_link_libraries(bb-gpu-capabilities PRIVATE Vulkan::Vulkan d3d12 dxgi)
    # "Play Bloodborne.exe": the game with the launcher's saved settings, no launcher window.
    add_executable(bb-play WIN32 ../packaging/windows/play.c ../packaging/windows/play.rc)
    target_compile_options(bb-play PRIVATE -municode)
    target_link_options(bb-play PRIVATE -municode)
endif()

# Explicit test targets; neither launches the game nor needs a Vulkan device.
add_executable(hang-snapshot-test EXCLUDE_FROM_ALL ../tests/test_hang_snapshot.cpp)
target_compile_options(hang-snapshot-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(hang-snapshot-test PRIVATE ..)

add_executable(fsr411-requirements-test EXCLUDE_FROM_ALL ../tests/test_fsr411_requirements.cpp)
target_include_directories(fsr411-requirements-test PRIVATE shim)
target_link_libraries(fsr411-requirements-test PRIVATE Vulkan::Headers)
target_compile_options(fsr411-requirements-test PRIVATE -UNDEBUG -Wall -Wextra -Werror -Wno-missing-field-initializers)

add_executable(copy-shader-test EXCLUDE_FROM_ALL ../tests/test_copy_shader.cpp)
target_compile_options(copy-shader-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(copy-shader-test PRIVATE ..)

add_executable(command-buffer-test EXCLUDE_FROM_ALL ../tests/test_command_buffers.cpp)
target_compile_options(command-buffer-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(command-buffer-test PRIVATE ..)

add_executable(frame-rate-test EXCLUDE_FROM_ALL ../tests/test_frame_rate.cpp)
target_compile_options(frame-rate-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(frame-rate-test PRIVATE ..)

add_executable(fsr4vk-post-test EXCLUDE_FROM_ALL ../tests/test_fsr4vk_post.cpp
    shadps4/video_core/renderer_vulkan/fsr4vk_post.cpp)
target_include_directories(fsr4vk-post-test PRIVATE shadps4)
target_compile_options(fsr4vk-post-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(fsr4vk-post-test PRIVATE PkgConfig::XXHASH)

add_executable(flip-tail-test EXCLUDE_FROM_ALL ../tests/test_flip_tail.cpp)
target_compile_options(flip-tail-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(flip-tail-test PRIVATE ..)

# The GCN float rules of the shader translator (Profile::gcn_float_rules, BB_GCN_FLOAT). On
# Windows with the runtime, as rt-guard-test.
if (WIN32)
    add_executable(gcn-float-test EXCLUDE_FROM_ALL ../tests/test_gcn_float_rules.cpp ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(gcn-float-test PRIVATE .. ../src shim shadps4 third_party/gcn/include
        third_party/sirit/externals/SPIRV-Headers/include)
    target_link_libraries(gcn-float-test PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
else()
    add_executable(gcn-float-test EXCLUDE_FROM_ALL ../tests/test_gcn_float_rules.cpp ../tests/test_gpu_runtime_stubs.cpp)
    target_include_directories(gcn-float-test PRIVATE shim shadps4 third_party/gcn/include
        third_party/sirit/externals/SPIRV-Headers/include)
    target_link_libraries(gcn-float-test PRIVATE bbgpu)
endif()

# The float render-target guard of the shader translator (export.cpp, BB_NAN_GUARD).
if (WIN32)
    add_executable(rt-guard-test EXCLUDE_FROM_ALL ../tests/test_rt_guard.cpp ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(rt-guard-test PRIVATE .. ../src shim shadps4 third_party/gcn/include
        third_party/sirit/externals/SPIRV-Headers/include)
    target_link_libraries(rt-guard-test PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
else()
    add_executable(rt-guard-test EXCLUDE_FROM_ALL ../tests/test_rt_guard.cpp ../tests/test_gpu_runtime_stubs.cpp)
    target_include_directories(rt-guard-test PRIVATE shim shadps4 third_party/gcn/include
        third_party/sirit/externals/SPIRV-Headers/include)
    target_link_libraries(rt-guard-test PRIVATE bbgpu)
endif()

add_executable(motion-history-test EXCLUDE_FROM_ALL ../tests/test_motion_history.cpp)
target_compile_options(motion-history-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(motion-history-test PRIVATE ..)
add_executable(rt-cache-policy-test EXCLUDE_FROM_ALL ../tests/test_rt_cache_policy.cpp)
target_compile_options(rt-cache-policy-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(rt-cache-policy-test PRIVATE ..)

add_executable(rt-opaque-layout-test EXCLUDE_FROM_ALL ../tests/test_rt_opaque_layout.cpp)
target_include_directories(rt-opaque-layout-test PRIVATE ..)
add_executable(rt-sprite-lights-test EXCLUDE_FROM_ALL ../tests/test_rt_sprite_lights.cpp
    shadps4/video_core/renderer_vulkan/rt_sprite_lights.cpp)
target_compile_options(rt-sprite-lights-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(rt-sprite-lights-test PRIVATE shadps4)
add_executable(rt-sprite-marks-test EXCLUDE_FROM_ALL ../tests/test_rt_sprite_marks.cpp
    shadps4/video_core/renderer_vulkan/rt_sprite_marks.cpp)
target_compile_options(rt-sprite-marks-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(rt-sprite-marks-test PRIVATE .. shim shadps4)
add_executable(rt-lamp-marks-test EXCLUDE_FROM_ALL ../tests/test_rt_lamp_marks.cpp
    shadps4/video_core/renderer_vulkan/rt_lamp_marks.cpp)
target_compile_options(rt-lamp-marks-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(rt-lamp-marks-test PRIVATE shadps4)
add_executable(rt-map-files-test EXCLUDE_FROM_ALL ../tests/test_rt_map_files.cpp
    shadps4/video_core/renderer_vulkan/rt_map_files.cpp)
target_compile_options(rt-map-files-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(rt-map-files-test PRIVATE .. shadps4)
target_link_libraries(rt-map-files-test PRIVATE miniz::miniz)
add_executable(rt-mesh-marks-test EXCLUDE_FROM_ALL ../tests/test_rt_mesh_marks.cpp
    shadps4/video_core/renderer_vulkan/rt_mesh_marks_file.cpp)
target_compile_options(rt-mesh-marks-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(rt-mesh-marks-test PRIVATE .. shim shadps4)
target_link_libraries(rt-mesh-marks-test PRIVATE Vulkan::Headers)
if (NOT WIN32)
    add_executable(object-motion-cache-test EXCLUDE_FROM_ALL ../tests/test_object_motion_cache.cpp
        ../tests/test_gpu_runtime_stubs.cpp)
    target_include_directories(object-motion-cache-test PRIVATE .. shim shadps4 third_party/gcn/include)
    target_link_libraries(object-motion-cache-test PRIVATE bbgpu)
endif()
if (WIN32)
    add_executable(motion-shader-test EXCLUDE_FROM_ALL ../tests/test_motion_shaders.cpp
        ../tests/test_motion_shader_gpu.cpp ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(motion-shader-test PRIVATE .. ../src shim shadps4 third_party/gcn/include)
    target_link_libraries(motion-shader-test PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
else()
    add_executable(motion-shader-test EXCLUDE_FROM_ALL ../tests/test_motion_shaders.cpp
        ../tests/test_motion_shader_gpu.cpp ../tests/test_gpu_runtime_stubs.cpp)
    target_include_directories(motion-shader-test PRIVATE shim shadps4 third_party/gcn/include)
    target_link_libraries(motion-shader-test PRIVATE bbgpu)
endif()
add_executable(ui-composition-test EXCLUDE_FROM_ALL ../tests/test_ui_composition.cpp)
target_compile_options(ui-composition-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(ui-composition-test PRIVATE ..)
add_executable(ui-composition-sharp-test EXCLUDE_FROM_ALL ../tests/test_ui_composition_sharp.cpp)
target_compile_options(ui-composition-sharp-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(ui-composition-sharp-test PRIVATE ..)

if (WIN32)
    add_executable(scene-resolution-test EXCLUDE_FROM_ALL ../tests/test_scene_resolution.cpp
        ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(scene-resolution-test PRIVATE .. ../src)
    target_link_libraries(scene-resolution-test PRIVATE atrac9 onecore bcrypt ws2_32 -pthread)
else()
    add_executable(scene-resolution-test EXCLUDE_FROM_ALL ../tests/test_scene_resolution.cpp
        ../tests/test_gpu_runtime_stubs.cpp)
endif()
target_include_directories(scene-resolution-test PRIVATE shim shadps4 third_party/gcn/include)
# The test's Vulkan-Hpp inline methods have a different set of platform extensions
# from vk_platform.cpp. Keep them local and use an explicit dispatcher in the test.
# Match bbgpu's Vulkan-Hpp dispatcher layout; the test re-enables its own
# assertions after including the renderer headers.
target_compile_options(scene-resolution-test PRIVATE -fPIC)
set_source_files_properties(../tests/test_scene_resolution.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(scene-resolution-test PRIVATE bbgpu)
add_executable(taa-shader-test EXCLUDE_FROM_ALL ../tests/test_taa_shader.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(taa-shader-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(taa-shader-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_taa_shader.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(taa-shader-test PRIVATE bbgpu)
add_dependencies(taa-shader-test host_shaders)

add_executable(rt-exposure-test EXCLUDE_FROM_ALL ../tests/test_rt_exposure.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-exposure-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
# Match bbgpu and scene-resolution-test when compiling the Vulkan-Hpp dispatcher.
target_compile_options(rt-exposure-test PRIVATE -fPIC)
set_source_files_properties(../tests/test_rt_exposure.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(rt-exposure-test PRIVATE bbgpu)
if (WIN32)
    target_link_libraries(rt-exposure-test PRIVATE onecore)
endif()
add_dependencies(rt-exposure-test host_shaders)

add_executable(rt-camera-light-test EXCLUDE_FROM_ALL ../tests/test_rt_camera_light.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-camera-light-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(rt-camera-light-test PRIVATE -fPIC)
set_source_files_properties(../tests/test_rt_camera_light.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(rt-camera-light-test PRIVATE bbgpu)
if (WIN32)
    target_link_libraries(rt-camera-light-test PRIVATE onecore)
endif()
add_dependencies(rt-camera-light-test host_shaders)

add_executable(camera-motion-test EXCLUDE_FROM_ALL ../tests/test_camera_motion.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(camera-motion-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(camera-motion-test PRIVATE -UNDEBUG -fPIC)
target_link_libraries(camera-motion-test PRIVATE bbgpu)
add_dependencies(camera-motion-test host_shaders)

# bbport: the generated SRT walker with tables that change between draws (null and bad pointers):
# ninja -C out/gpu srt-walker-test, then run it. No GPU.
add_executable(srt-walker-test EXCLUDE_FROM_ALL ../tests/test_srt_walker.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(srt-walker-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(srt-walker-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_srt_walker.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(srt-walker-test PRIVATE bbgpu)
if (WIN32)
    target_link_libraries(srt-walker-test PRIVATE onecore)
endif()

# bbport: which mouse input is the controller's (a mapping program's): ninja -C out/gpu pad-use-test,
# then run it. No SDL, no GPU.
add_executable(pad-use-test EXCLUDE_FROM_ALL ../tests/test_pad_use.cpp)
target_include_directories(pad-use-test PRIVATE shim)
target_compile_options(pad-use-test PRIVATE -UNDEBUG)

add_executable(motion-storage-test EXCLUDE_FROM_ALL ../tests/test_motion_storage.cpp)
target_include_directories(motion-storage-test PRIVATE shadps4)
target_compile_options(motion-storage-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

# bbport: when the video memory banner comes up: ninja -C out/gpu vram-warning-test, then run it.
# No GPU.
add_executable(vram-warning-test EXCLUDE_FROM_ALL ../tests/test_vram_warning.cpp)
target_include_directories(vram-warning-test PRIVATE shim)
target_compile_options(vram-warning-test PRIVATE -UNDEBUG)

# bbport: one file read from two threads, pread next to seek + read: ninja -C out/gpu
# file-positions-test, then run it in the source tree (it writes under out/). No GPU, no game.
if (WIN32)
    add_executable(file-positions-test EXCLUDE_FROM_ALL ../tests/test_file_positions.c ../src/compat_win.c)
    target_include_directories(file-positions-test PRIVATE ../src)
    target_compile_options(file-positions-test PRIVATE -UNDEBUG)
    target_link_libraries(file-positions-test PRIVATE bcrypt -pthread)
endif()

# bbport: keyboard and mouse button prompt icons: ninja -C out/gpu prompt-icons-test, then run it
# (with a folder argument it writes each icon drawn and encoded, for viewing).
add_executable(prompt-icons-test EXCLUDE_FROM_ALL ../tests/test_prompt_icons.cpp shim/bbport_prompt_icons.cpp)
target_include_directories(prompt-icons-test PRIVATE shim third_party/imgui)
target_compile_definitions(prompt-icons-test PRIVATE
    BB_TEST_FONT="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf")
target_compile_options(prompt-icons-test PRIVATE -UNDEBUG)

# bbport: FSR 4 benchmark outside the game (tools/fsr4_bench.cpp): ninja -C out/gpu fsr4-bench.
add_executable(upscaler-support-test EXCLUDE_FROM_ALL ../tests/test_upscaler_support.cpp
    shim/bbport_settings.cpp)
target_include_directories(upscaler-support-test PRIVATE shim)
target_compile_options(upscaler-support-test PRIVATE -UNDEBUG)

add_executable(pt-quality-test EXCLUDE_FROM_ALL ../tests/test_pt_quality.cpp
    shim/bbport_settings.cpp)
target_include_directories(pt-quality-test PRIVATE shim)
target_compile_options(pt-quality-test PRIVATE -UNDEBUG)

add_executable(shared-graphics-test EXCLUDE_FROM_ALL ../tests/test_shared_graphics.cpp
    shim/bbport_settings.cpp)
target_include_directories(shared-graphics-test PRIVATE shim)
target_compile_options(shared-graphics-test PRIVATE -UNDEBUG)

if (WIN32)
    add_executable(pc-menu-upscaler-test EXCLUDE_FROM_ALL ../tests/test_pc_menu_upscaler.cpp
        ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(pc-menu-upscaler-test PRIVATE .. ../src shim shadps4 third_party/gcn/include)
    target_link_libraries(pc-menu-upscaler-test PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
    add_executable(shared-graphics-overlay-test EXCLUDE_FROM_ALL ../tests/test_shared_graphics_overlay.cpp
        ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(shared-graphics-overlay-test PRIVATE .. ../src shim shadps4
        third_party/gcn/include third_party/imgui third_party/imgui/backends)
    target_compile_definitions(shared-graphics-overlay-test PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES
        BB_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf")
    target_compile_options(shared-graphics-overlay-test PRIVATE -UNDEBUG)
    target_link_libraries(shared-graphics-overlay-test PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
endif()

add_executable(fsr4-bench EXCLUDE_FROM_ALL tools/fsr4_bench.cpp
    shadps4/video_core/renderer_vulkan/fsr411/fsr411.cpp)
target_include_directories(fsr4-bench PRIVATE shadps4/video_core/renderer_vulkan/fsr411)
target_link_libraries(fsr4-bench PRIVATE ffx-vulkan::fsr4-v07-vulkan ffx-vulkan::fsr4-v07-assets Vulkan::Vulkan)

if (WIN32)
    include(fg401_dx12/CMakeLists.txt)
    add_executable(pc-menu-framegen-test EXCLUDE_FROM_ALL ../tests/test_pc_menu_framegen.cpp
        ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(pc-menu-framegen-test PRIVATE .. ../src shim shadps4 third_party/gcn/include)
    target_link_libraries(pc-menu-framegen-test PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
endif()

# Compare the actual host RCAS shaders, including the legacy FP16 -> FP32 blit.
# Standalone Vulkan context: no game, runtime stubs or window is needed.
add_executable(fsr411-sharpen-test EXCLUDE_FROM_ALL ../tests/test_fsr411_sharpen.cpp)
target_include_directories(fsr411-sharpen-test PRIVATE shim shadps4 ${SHADER_INCLUDE})
target_compile_options(fsr411-sharpen-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_fsr411_sharpen.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(fsr411-sharpen-test PRIVATE Vulkan::Vulkan)
add_dependencies(fsr411-sharpen-test host_shaders)

# The check before indirect dispatches (vk_indirect_guard.h) on a real device, without the game.
add_executable(indirect-guard-test EXCLUDE_FROM_ALL ../tests/test_indirect_guard.cpp)
target_include_directories(indirect-guard-test PRIVATE shim shadps4 ${SHADER_INCLUDE})
target_compile_options(indirect-guard-test PRIVATE -UNDEBUG -fPIC)
target_link_libraries(indirect-guard-test PRIVATE Vulkan::Vulkan)
add_dependencies(indirect-guard-test host_shaders)

add_executable(fsr41-fused-output-test EXCLUDE_FROM_ALL ../tests/test_fsr41_fused_output.cpp)
target_include_directories(fsr41-fused-output-test PRIVATE shim shadps4 ${SHADER_INCLUDE})
target_compile_options(fsr41-fused-output-test PRIVATE -fPIC)
target_link_libraries(fsr41-fused-output-test PRIVATE Vulkan::Vulkan)
# Present pacing with low latency (bbport_present_pacing.h): plain arithmetic, no device.
add_executable(present-pacing-test EXCLUDE_FROM_ALL ../tests/test_present_pacing.cpp)
target_include_directories(present-pacing-test PRIVATE shim)
target_compile_options(present-pacing-test PRIVATE -UNDEBUG)

add_dependencies(fsr41-fused-output-test host_shaders)

# Normalize dependency include paths for the Windows driver integration.
foreach(dependency PkgConfig::FFMPEG PkgConfig::SDL3 PkgConfig::XXHASH)
  get_target_property(includes ${dependency} INTERFACE_INCLUDE_DIRECTORIES)
  if(includes)
    set(normalized)
    foreach(directory IN LISTS includes)
      file(REAL_PATH "${directory}" canonical)
      list(APPEND normalized "${canonical}")
    endforeach()
    set_property(TARGET ${dependency} PROPERTY INTERFACE_INCLUDE_DIRECTORIES "${normalized}")
  endif()
endforeach()

if (WIN32)
    add_executable(scaled-motion-debug-test EXCLUDE_FROM_ALL ../tests/test_scaled_motion_debug.cpp
        ${BB_RUNTIME} ../src/compat_win.c)
    target_include_directories(scaled-motion-debug-test PRIVATE .. ../src shim shadps4 ${SHADER_INCLUDE})
    target_link_libraries(scaled-motion-debug-test PRIVATE bbgpu atrac9 onecore bcrypt ws2_32 -pthread)
else()
    add_executable(scaled-motion-debug-test EXCLUDE_FROM_ALL ../tests/test_scaled_motion_debug.cpp
        ../tests/test_gpu_runtime_stubs.cpp)
    target_include_directories(scaled-motion-debug-test PRIVATE .. shim shadps4 ${SHADER_INCLUDE})
    target_link_libraries(scaled-motion-debug-test PRIVATE bbgpu)
endif()
