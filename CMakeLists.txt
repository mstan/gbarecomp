cmake_minimum_required(VERSION 3.20)
project(gbarecomp C CXX)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/GbaBuildProfile.cmake")

option(GBARECOMP_DETAILED_PHASE_PROFILE "Build additional opt-in device phase timers" OFF)
# Hardware audio owns its internal sample-event windows and the scanline
# compositor draws in visible front-to-back order: both are the only paths now
# (exact output, fewer device materializations / less composition work).
foreach(_removed GBARECOMP_DEVICE_AUDIO_WINDOWS GBARECOMP_ORDERED_SCANLINE_EXPERIMENT)
    if(DEFINED ${_removed})
        message(FATAL_ERROR "${_removed} was removed: that path is always used now")
    endif()
endforeach()
option(GBARECOMP_NATIVE_REGIONS "Build bounded native CPU/RAM region experiment" OFF)
if(DEFINED GBARECOMP_NATIVE_RAM_CODE_VIEWS)
    message(FATAL_ERROR "GBARECOMP_NATIVE_RAM_CODE_VIEWS was removed: RAM code always borrows its live view per activation")
endif()
# GbaBuildProfile selects native frame ownership for HLE, with the old
# scanline compositor confined to the named LLE execution profile.
option(GBARECOMP_DEFERRED_HD_EXPERIMENT "Exercise immutable HD jobs with portable readback" OFF)
if(GBARECOMP_GPU_HD_EXPERIMENT)
    set_property(SOURCE src/runtime/runtime.cpp src/runtime/host_window.cpp APPEND PROPERTY COMPILE_DEFINITIONS GBARECOMP_GPU_HD_EXPERIMENT=1)
endif()
if(GBARECOMP_DEFERRED_HD_EXPERIMENT)
    set_property(SOURCE src/runtime/runtime.cpp APPEND PROPERTY COMPILE_DEFINITIONS GBARECOMP_DEFERRED_HD_EXPERIMENT=1)
endif()
if(GBARECOMP_DETAILED_PHASE_PROFILE)
    set_property(SOURCE src/runtime/runtime_bus_bridge.cpp src/armv4t/runtime_arm.cpp
        src/gba/gba_ppu.cpp src/gba/gba_high_resolution.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS GBARECOMP_DETAILED_PHASE_PROFILE=1)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(DEFINED GBARECOMP_BIOS_MATH_IMPLEMENTATION)
    message(FATAL_ERROR "GBARECOMP_BIOS_MATH_IMPLEMENTATION was removed: the BIOS HLE catalog "
        "(default) includes Div/DivArm/ArcTan2. Use GBARECOMP_BIOS_IMPLEMENTATION=HLE|LLE.")
endif()
set(GBARECOMP_BIOS_IMPLEMENTATION "HLE" CACHE STRING
    "BIOS services: native SWI catalog + firmware IRQ/wait (HLE) or the recompiled real BIOS for everything (LLE)")
set_property(CACHE GBARECOMP_BIOS_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT GBARECOMP_BIOS_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "GBARECOMP_BIOS_IMPLEMENTATION must be LLE or HLE")
endif()

set(GBARECOMP_MP2K_IMPLEMENTATION "HLE" CACHE STRING
    "MP2K mixer: shared native SDK service with counted guest coverage, or named LLE reference")
set_property(CACHE GBARECOMP_MP2K_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT GBARECOMP_MP2K_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "GBARECOMP_MP2K_IMPLEMENTATION must be LLE or HLE")
endif()
# Supported SDK bindings are derived from the original image by the producer.
# Unknown code or mutable RAM never masquerades as a successful native call.

set(GBARECOMP_SCANLINE_IMPLEMENTATION "HLE" CACHE STRING
    "Shared native scanline renderer implementation (LLE or HLE)")
set_property(CACHE GBARECOMP_SCANLINE_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT GBARECOMP_SCANLINE_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "GBARECOMP_SCANLINE_IMPLEMENTATION must be LLE or HLE")
endif()
set(GBARECOMP_HD_SAMPLER_IMPLEMENTATION "HLE" CACHE STRING
    "High-resolution affine sampler: cached surface HLE or direct tiled LLE")
set_property(CACHE GBARECOMP_HD_SAMPLER_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT GBARECOMP_HD_SAMPLER_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "GBARECOMP_HD_SAMPLER_IMPLEMENTATION must be LLE or HLE")
endif()
set(GBARECOMP_DMA_RAM_IMPLEMENTATION "HLE" CACHE STRING
    "Contiguous ordinary-RAM DMA: bulk copy (HLE, default) or one bus access per unit (LLE)")
set_property(CACHE GBARECOMP_DMA_RAM_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT GBARECOMP_DMA_RAM_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "GBARECOMP_DMA_RAM_IMPLEMENTATION must be LLE or HLE")
endif()

set(GBARECOMP_CPU_TIMING_IMPLEMENTATION "HLE" CACHE STRING
    "Generated cartridge code timing: block-charged HLE or exact per-instruction LLE (gba_recompile default)")
set_property(CACHE GBARECOMP_CPU_TIMING_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT GBARECOMP_CPU_TIMING_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "GBARECOMP_CPU_TIMING_IMPLEMENTATION must be LLE or HLE")
endif()
if(GBARECOMP_CPU_TIMING_IMPLEMENTATION STREQUAL "LLE")
    message(STATUS "gbarecomp: CPU timing LLE selected: gba_recompile emits exact per-instruction timing")
endif()

set(GBARECOMP_MEMORY_IMPLEMENTATION "HLE" CACHE STRING
    "Ordinary RAM access: native backing arrays (HLE) or full bus (LLE)")
set_property(CACHE GBARECOMP_MEMORY_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT GBARECOMP_MEMORY_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "GBARECOMP_MEMORY_IMPLEMENTATION must be LLE or HLE")
endif()
set(GBARECOMP_PRESENTATION_IMPLEMENTATION "HLE" CACHE STRING
    "Host upload: fused native-format color conversion (HLE) or RGB24 (LLE)")
set_property(CACHE GBARECOMP_PRESENTATION_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT GBARECOMP_PRESENTATION_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "GBARECOMP_PRESENTATION_IMPLEMENTATION must be LLE or HLE")
endif()
if(GBARECOMP_PRESENTATION_IMPLEMENTATION STREQUAL "HLE")
    set_property(SOURCE src/runtime/host_window.cpp src/runtime/color_lut.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS GBARECOMP_NATIVE_PRESENTATION=1)
endif()
# The runner's exit path audit names every build selection, including those
# compiled into other translation units.
if(GBARECOMP_MP2K_IMPLEMENTATION STREQUAL "HLE")
    set_property(SOURCE src/runtime/runtime.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS GBARECOMP_MP2K_SELECTION_HLE=1)
endif()
if(GBARECOMP_MEMORY_IMPLEMENTATION STREQUAL "HLE")
    set_property(SOURCE src/runtime/runtime_bus_bridge.cpp src/runtime/runtime.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS GBARECOMP_NATIVE_MEMORY=1)
endif()

# Large generated corpora are expensive to rebuild in fresh build trees.
# Reuse identical objects automatically when ccache/sccache is available, while
# preserving an explicit launcher selected by the parent project or user.
set(GBARECOMP_COMPILER_CACHE "AUTO" CACHE STRING
    "Compiler cache: AUTO, OFF, or a ccache/sccache executable")
# The enclosing console owns the cache in embedded builds. Setting a CMake
# cache variable here would change its compiler invocation for every target.
if(GBARECOMP_COMPILER_CACHE STREQUAL "OFF")
    if(GBARECOMP_MANAGED_COMPILER_CACHE_PROGRAM AND
       "${CMAKE_C_COMPILER_LAUNCHER}" STREQUAL
           "${GBARECOMP_MANAGED_COMPILER_CACHE_PROGRAM}")
        unset(CMAKE_C_COMPILER_LAUNCHER CACHE)
    endif()
    if(GBARECOMP_MANAGED_COMPILER_CACHE_PROGRAM AND
       "${CMAKE_CXX_COMPILER_LAUNCHER}" STREQUAL
           "${GBARECOMP_MANAGED_COMPILER_CACHE_PROGRAM}")
        unset(CMAKE_CXX_COMPILER_LAUNCHER CACHE)
    endif()
    unset(GBARECOMP_MANAGED_COMPILER_CACHE_PROGRAM CACHE)
elseif(NOT GBARECOMP_EMBEDDED AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    unset(GBARECOMP_COMPILER_CACHE_PROGRAM CACHE)
    if(GBARECOMP_COMPILER_CACHE STREQUAL "AUTO")
        find_program(GBARECOMP_COMPILER_CACHE_PROGRAM
            NAMES sccache ccache
            HINTS C:/msys64/mingw64/bin)
    elseif(EXISTS "${GBARECOMP_COMPILER_CACHE}")
        set(GBARECOMP_COMPILER_CACHE_PROGRAM
            "${GBARECOMP_COMPILER_CACHE}")
    else()
        find_program(GBARECOMP_COMPILER_CACHE_PROGRAM
            NAMES "${GBARECOMP_COMPILER_CACHE}")
    endif()
    if(GBARECOMP_COMPILER_CACHE_PROGRAM)
        set(CMAKE_C_COMPILER_LAUNCHER
            "${GBARECOMP_COMPILER_CACHE_PROGRAM}" CACHE STRING
            "Launcher for C compilation")
        set(CMAKE_CXX_COMPILER_LAUNCHER
            "${GBARECOMP_COMPILER_CACHE_PROGRAM}" CACHE STRING
            "Launcher for C++ compilation")
        set(GBARECOMP_MANAGED_COMPILER_CACHE_PROGRAM
            "${GBARECOMP_COMPILER_CACHE_PROGRAM}" CACHE INTERNAL
            "Compiler launcher selected by gbarecomp" FORCE)
        message(STATUS "gbarecomp: compiler cache enabled: "
            "${GBARECOMP_COMPILER_CACHE_PROGRAM}")
    else()
        message(STATUS "gbarecomp: compiler cache not found")
    endif()
endif()

if(MSVC)
    add_compile_options(/W3 /permissive- /Zc:__cplusplus)
else()
    add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

# WebAssembly: generated code relies on guaranteed tail calls (runtime_arm.h,
# GBARECOMP_TAIL_*). Without -mtail-call clang silently ignores musttail, so the
# header refuses to compile; enable the feature for every target and the link.
if(EMSCRIPTEN)
    add_compile_options(-mtail-call)
    add_link_options(-mtail-call)
endif()

# ─────────────────────────────────────────────────────────────────────────────
# SDL2 — soft dependency. When present we build host_window.cpp with the
# real SDL backend; otherwise it compiles as a no-op stub. CI and headless
# environments stay buildable either way.
#
# Avoid `find_package(SDL2 CONFIG)` on MSYS2: that target's
# INTERFACE_INCLUDE_DIRECTORIES is `-isystem /mingw64/include`, which
# breaks libstdc++'s `#include_next <stdlib.h>` chain.
# Avoid `C:/...` HINTS too: CMake-on-MSYS records them but mangles the
# emitted -I flag with the build dir prefix.
# ─────────────────────────────────────────────────────────────────────────────
set(GBARECOMP_SDL2_OK FALSE)
set(GBARECOMP_MINGW_PREFIX_UNIX "/c/msys64/mingw64" CACHE PATH
    "MSYS2 mingw64 install root, in Unix form, used for finding SDL2")

# Release builds bake SDL2 + libstdc++ + libgcc + libwinpthread into
# the executable so the shipped .exe has no DLL dependencies on a
# vanilla Windows install. Dev / debug builds keep the dynamic SDL2
# link so iteration is fast.
option(GBARECOMP_STATIC_RELEASE
    "Statically link SDL2 + the mingw C++ runtime into release exes"
    OFF)
option(GBARECOMP_SELFHEAL_RECOMPILE_DEFAULT
    "Enable runtime self-heal overlay compilation by default"
    ON)

# First-divergence co-simulation oracle (COSIM_ORACLE.md). When ON, compiles the
# cosim full-state hash + cycle-keyed park/step TCP engine and arms the runtime_tick
# checkpoint hook. Defined PUBLIC on gbarecomp_debug so it propagates through
# gbarecomp_runtime (runtime.cpp / runtime_bus_bridge.cpp) to the game exe. The
# force-interp backend (g_force_interp / GBARECOMP_FORCE_INTERP) is always compiled
# and independent of this option. OFF = byte-identical to a normal build.
option(GBA_COSIM
    "Build the first-divergence co-simulation oracle (state hash + TCP park/step)"
    OFF)

option(GBARECOMP_EMBEDDED "Build the handheld runtime without standalone applications" OFF)
if(GBARECOMP_EMBEDDED)
    set(GBARECOMP_SELFHEAL_RECOMPILE_DEFAULT OFF)
    set(GBARECOMP_RUNTIME_UI_ROOT "")
endif()
if(NOT EMSCRIPTEN AND (NOT GBARECOMP_EMBEDDED OR GBARECOMP_MULTIBOOT_DIR))
if(ANDROID AND TARGET SDL2::SDL2)
    # Android applications provide SDL from the parent Gradle/CMake project.
    # Reusing that target keeps SDLActivity's libSDL2.so as the single backend.
    set(GBARECOMP_SDL2_OK TRUE)
    set(SDL2_LIBRARIES SDL2::SDL2)
    get_target_property(SDL2_INCLUDE_DIRS SDL2::SDL2
                        INTERFACE_INCLUDE_DIRECTORIES)
    message(STATUS "gbarecomp: using parent-provided Android SDL2 target")
else()
find_path(SDL2_INCLUDE_DIR
    NAMES SDL.h
    PATH_SUFFIXES SDL2 SDL2/include
    HINTS ${GBARECOMP_MINGW_PREFIX_UNIX}/include
)
if(GBARECOMP_STATIC_RELEASE)
    # Pin the static archives directly. CMake's find_library would
    # prefer libSDL2.dll.a on a default MSYS2 install. Try the Unix
    # form first (works under msys2 shells), fall back to the native
    # Windows path (works under PowerShell / cmd).
    set(SDL2_STATIC_LIB_CANDIDATES
        ${GBARECOMP_MINGW_PREFIX_UNIX}/lib/libSDL2.a
        C:/msys64/mingw64/lib/libSDL2.a)
    set(SDL2_LIBRARY "")
    foreach(_cand IN LISTS SDL2_STATIC_LIB_CANDIDATES)
        if(EXISTS "${_cand}")
            set(SDL2_LIBRARY      "${_cand}")
            string(REPLACE "libSDL2.a" "libSDL2main.a"
                   SDL2_MAIN_LIBRARY "${_cand}")
            break()
        endif()
    endforeach()
    if(SDL2_LIBRARY STREQUAL "" OR NOT EXISTS "${SDL2_MAIN_LIBRARY}")
        message(FATAL_ERROR
            "GBARECOMP_STATIC_RELEASE=ON but libSDL2.a / libSDL2main.a "
            "not found. Searched: ${SDL2_STATIC_LIB_CANDIDATES}")
    endif()
    # SDL2 static depends on a list of Windows system libs that
    # libSDL2.dll already pulls in transitively when dynamic.
    # (From `pkg-config --static --libs sdl2`.)
    # Use full paths to libSDL2.a + libSDL2main.a — `-lSDL2` would let
    # the linker prefer libSDL2.dll.a (dynamic import) over libSDL2.a.
    set(SDL2_STATIC_SYSDEPS
        -lmingw32
        ${SDL2_MAIN_LIBRARY}
        ${SDL2_LIBRARY}
        -lm
        -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32
        -lversion -luuid -ladvapi32 -lsetupapi -lshell32 -ldinput8
        -mwindows)
else()
    find_library(SDL2_LIBRARY
        NAMES SDL2
        HINTS ${GBARECOMP_MINGW_PREFIX_UNIX}/lib
    )
endif()

if(SDL2_INCLUDE_DIR AND SDL2_LIBRARY)
    set(GBARECOMP_SDL2_OK TRUE)
    set(SDL2_INCLUDE_DIRS ${SDL2_INCLUDE_DIR})
    if(GBARECOMP_STATIC_RELEASE)
        set(SDL2_LIBRARIES ${SDL2_STATIC_SYSDEPS})
    else()
        set(SDL2_LIBRARIES ${SDL2_LIBRARY})
    endif()
    message(STATUS "gbarecomp: SDL2 found — inc=${SDL2_INCLUDE_DIR} lib=${SDL2_LIBRARY} static=${GBARECOMP_STATIC_RELEASE}")
else()
    message(STATUS "gbarecomp: SDL2 NOT found — host_window will stub out (inc=${SDL2_INCLUDE_DIR} lib=${SDL2_LIBRARY})")
endif()

endif()

endif() # NOT EMSCRIPTEN: never discover host SDL for wasm

if(GBARECOMP_STATIC_RELEASE)
    # NOTE: -static / -static-libgcc / -static-libstdc++ MUST be set
    # via -DCMAKE_EXE_LINKER_FLAGS at configure time (see package_release.ps1).
    # add_link_options() here would only apply to targets defined in
    # gbarecomp's subdir, not to a parent project that includes us via
    # add_subdirectory() (e.g. MinishCapRecomp). The cache var works
    # across the whole tree.
endif()

# ─────────────────────────────────────────────────────────────────────────────
# armv4t — portable ARM7TDMI decoder, IR, codegen. Reusable for ARM9 later.
# Must NOT depend on src/gba or src/runtime.
# ─────────────────────────────────────────────────────────────────────────────
# Parent game projects can opt into a double-clickable MinGW development
# directory without duplicating the same four-DLL staging recipe. Static
# release targets deliberately skip this because those dependencies are baked
# into the executable.
set(GBARECOMP_MINGW_RUNTIME_BIN "C:/msys64/mingw64/bin"
    CACHE PATH "Directory containing MinGW runtime DLLs for development builds")

function(gbarecomp_stage_mingw_runtime target_name)
    if(NOT TARGET "${target_name}")
        message(FATAL_ERROR
            "gbarecomp_stage_mingw_runtime: unknown target '${target_name}'")
    endif()
    if(NOT WIN32 OR NOT MINGW OR GBARECOMP_STATIC_RELEASE)
        return()
    endif()

    foreach(runtime_dll IN ITEMS
            SDL2.dll
            libgcc_s_seh-1.dll
            libstdc++-6.dll
            libwinpthread-1.dll)
        set(runtime_source "${GBARECOMP_MINGW_RUNTIME_BIN}/${runtime_dll}")
        if(EXISTS "${runtime_source}")
            add_custom_command(TARGET "${target_name}" POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${runtime_source}"
                    "$<TARGET_FILE_DIR:${target_name}>/${runtime_dll}"
                VERBATIM)
        else()
            message(WARNING
                "gbarecomp: development runtime DLL not found: ${runtime_source}")
        endif()
    endforeach()
endfunction()

# The public forwarding headers select this engine's pinned core. Reused build
# trees must select the same implementation after switching engine checkouts.
set(ARM_RECOMP_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/arm-recomp-core" CACHE PATH
    "Pinned ARM frontend source root" FORCE)
if(GBARECOMP_EMBEDDED)
    set(RECOMP_SHARED_CORE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/external/shared-cores")
else()
    set(RECOMP_SHARED_CORE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/external/shared-cores" CACHE PATH
        "Engine-pinned shared service source root; caller/cache overrides are ignored" FORCE)
endif()
set(RECOMP_DIAGNOSTICS_REVIEW OFF)
if(GBARECOMP_BUILD_PROFILE STREQUAL "review" AND NOT GBARECOMP_EMBEDDED AND NOT EMSCRIPTEN AND NOT ANDROID AND NOT IOS)
    set(RECOMP_DIAGNOSTICS_BUILD_PURPOSE developer CACHE STRING "Shared diagnostics purpose" FORCE)
    set(RECOMP_DIAGNOSTICS_REVIEW ON)
else()
    set(RECOMP_DIAGNOSTICS_BUILD_PURPOSE player CACHE STRING "Shared diagnostics purpose" FORCE)
endif()
foreach(provider IN ITEMS mod persistence audio input diagnostics presentation)
    set(provider_root "${RECOMP_SHARED_CORE_ROOT}/recomp-${provider}-core")
    if(NOT EXISTS "${provider_root}/CMakeLists.txt")
        message(FATAL_ERROR "Missing shared provider ${provider_root}; initialize recursive submodules")
    endif()
    if(GBARECOMP_EMBEDDED AND (TARGET recomp_${provider}_core OR
       (provider STREQUAL "presentation" AND TARGET retro_presentation)))
        continue()
    endif()
    add_subdirectory("${provider_root}" "${CMAKE_CURRENT_BINARY_DIR}/shared-${provider}" EXCLUDE_FROM_ALL)
endforeach()
if(ANDROID)
    add_subdirectory("${RECOMP_SHARED_CORE_ROOT}/recomp-platform-core"
        "${CMAKE_CURRENT_BINARY_DIR}/shared-platform" EXCLUDE_FROM_ALL)
endif()
add_library(gbarecomp_shared_audio_headers INTERFACE)
target_include_directories(gbarecomp_shared_audio_headers INTERFACE
    "${RECOMP_SHARED_CORE_ROOT}/recomp-audio-core/include")
include("${ARM_RECOMP_CORE_DIR}/cmake/ArmRecompCore.cmake")
arm_recomp_core_sources(GBA_ARM_RECOMP_CORE_SOURCES armv4t_gba)
arm_recomp_core_include_dirs(GBA_ARM_RECOMP_CORE_INCLUDE_DIRS armv4t_gba)

add_library(gbarecomp_armv4t STATIC
    ${GBA_ARM_RECOMP_CORE_SOURCES}
    src/armv4t/runtime_arm.cpp
    src/armv4t/runtime_stats.cpp
    src/armv4t/symbol_lookup.cpp
)
target_include_directories(gbarecomp_armv4t PUBLIC
    src/armv4t
    ${GBA_ARM_RECOMP_CORE_INCLUDE_DIRS})
set_property(TARGET gbarecomp_armv4t PROPERTY POSITION_INDEPENDENT_CODE ON)
if(GBARECOMP_NATIVE_REGIONS)
    if(NOT GBARECOMP_CPU_TIMING_IMPLEMENTATION STREQUAL "LLE")
        message(FATAL_ERROR "GBARECOMP_NATIVE_REGIONS is superseded by block CPU timing (the default); "
            "it only applies to the exact GBARECOMP_CPU_TIMING_IMPLEMENTATION=LLE emission")
    endif()
    target_compile_definitions(gbarecomp_armv4t PUBLIC GBARECOMP_NATIVE_REGIONS=1)
endif()
# RAM-placed generated code checks its live bytes through a view borrowed once
# per activation (exact; measured cheaper than the out-of-line per-instruction lookup).
target_compile_definitions(gbarecomp_armv4t PUBLIC GBARECOMP_NATIVE_RAM_CODE_VIEWS=1)

# ─────────────────────────────────────────────────────────────────────────────
# recompile_core — function discovery + per-function codegen, as a LIBRARY.
# Extracted from tools/gba_recompile so the SAME emitter serves both the
# offline corpus build (the tool) and the Stage-2 runtime self-healing
# recompiler (a dispatch miss → emit one function → gcc → DLL). Depends only
# on armv4t (decoder/IR/codegen); must NOT depend on src/gba or src/runtime.
# ─────────────────────────────────────────────────────────────────────────────
add_library(gbarecomp_recompile_core STATIC
    src/recompile/function_finder.cpp
    src/recompile/callback_discovery.cpp
    src/recompile/emit_function.cpp
    src/recompile/ram_templates.cpp
    src/recompile/codegen_shards.cpp
    src/recompile/dispatch_table_entries.cpp
)
target_include_directories(gbarecomp_recompile_core PUBLIC src/recompile)
target_link_libraries(gbarecomp_recompile_core PUBLIC gbarecomp_armv4t)
set_property(TARGET gbarecomp_recompile_core PROPERTY POSITION_INDEPENDENT_CODE ON)
if(GBARECOMP_CPU_TIMING_IMPLEMENTATION STREQUAL "LLE")
    target_compile_definitions(gbarecomp_recompile_core PUBLIC GBARECOMP_CPU_TIMING_EXACT=1)
endif()

# ─────────────────────────────────────────────────────────────────────────────
# gba — GBA-specific bus, IO, IRQ, DMA, timers, PPU, audio, input, save, BIOS.
# Aggressively GBA-specific. Depends on armv4t for CPU types.
# ─────────────────────────────────────────────────────────────────────────────
add_library(gbarecomp_gba STATIC
    src/gba/gba_memory.cpp
    src/gba/gba_bus.cpp
    src/gba/gba_ereader.cpp
    src/gba/gba_waitstates.cpp
    src/gba/gba_matrix_memory.cpp
    src/gba/gba_io.cpp
    src/gba/gba_serial_device.cpp
    src/gba/gba_link_hub.cpp
    src/gba/gba_wireless.cpp
    src/gba/gba_simulation_state.cpp
    src/gba/gba_irq.cpp
    src/gba/gba_dma.cpp
    src/gba/gba_timers.cpp
    src/gba/gba_ppu.cpp
    src/gba/gba_native_cpu.cpp
    src/gba/gba_native_raster.cpp
    src/gba/gba_high_resolution.cpp
    src/gba/gba_audio.cpp
    src/gba/mod_audio.cpp
    src/gba/gba_m4a.cpp
    src/gba/audio_shadow.cpp
    src/gba/mp2k_shadow.cpp
    src/gba/mp2k_native.cpp
    src/gba/gba_input.cpp
    src/gba/gba_save.cpp
    src/gba/gba_gpio.cpp
    src/gba/gba_gyro.cpp
    src/gba/gba_solar.cpp
    src/gba/gba_rtc.cpp
    src/gba/gba_bios.cpp
    src/gba/gba_scheduler.cpp
    src/gba/gba_rom_header.cpp
    src/gba/sha1.cpp
    src/gba/crc32.cpp
)
target_include_directories(gbarecomp_gba PUBLIC src/gba)
if(GBARECOMP_NATIVE_DRAW_JOBS)
    target_compile_definitions(gbarecomp_gba PUBLIC GBARECOMP_NATIVE_DRAW_JOBS=1)
endif()
if(GBARECOMP_HD_SAMPLER_IMPLEMENTATION STREQUAL "HLE")
    set_property(SOURCE src/gba/gba_high_resolution.cpp APPEND PROPERTY COMPILE_DEFINITIONS GBARECOMP_HD_SAMPLER_HLE=1)
endif()
if(GBARECOMP_SCANLINE_IMPLEMENTATION STREQUAL "HLE")
    set_property(SOURCE src/gba/gba_ppu.cpp APPEND PROPERTY COMPILE_DEFINITIONS GBARECOMP_SCANLINE_HLE=1)
endif()
if(GBARECOMP_DMA_RAM_IMPLEMENTATION STREQUAL "HLE")
    target_compile_definitions(gbarecomp_gba PUBLIC GBARECOMP_DMA_RAM_HLE=1)
endif()
# src/debug for snapshot.h — the save-state SnapshotWriter/Reader are
# header-only, so this is an include-path dependency only (gbarecomp_gba
# does NOT link gbarecomp_debug; that would invert the layering).
target_include_directories(gbarecomp_gba PRIVATE src/debug)
target_link_libraries(gbarecomp_gba PUBLIC gbarecomp_armv4t)
set_property(TARGET gbarecomp_gba PROPERTY POSITION_INDEPENDENT_CODE ON)

# ─────────────────────────────────────────────────────────────────────────────
# heal_gate — P6 differential-gate primitives (snapshot/journal/diff). PURE:
# depends only on gbarecomp_gba (GbaBus + ArmCpuState), no runtime globals, so
# it unit-tests standalone and the runtime gate state machine layers on top.
# ─────────────────────────────────────────────────────────────────────────────
add_library(gbarecomp_heal_gate STATIC src/runtime/heal_gate.cpp)
target_include_directories(gbarecomp_heal_gate PUBLIC src/runtime)
target_link_libraries(gbarecomp_heal_gate PUBLIC gbarecomp_gba)
set_property(TARGET gbarecomp_heal_gate PROPERTY POSITION_INDEPENDENT_CODE ON)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/GbaRuntimeTargets.cmake")

# ─────────────────────────────────────────────────────────────────────────────
# runtime — what game binaries link against. Dispatch, host glue.
# ─────────────────────────────────────────────────────────────────────────────
option(GBARECOMP_ENABLE_MODS
    "Build the GBA mod package loader and trusted-plugin runtime"
    OFF)

add_library(gbarecomp_runtime STATIC
    src/runtime/multiplayer_config.cpp
    src/runtime/multiplayer_session.cpp
    src/runtime/multiplayer_slice.cpp
    src/runtime/runtime.cpp
    src/runtime/execution_coverage.cpp
    src/runtime/mp2k_runtime.cpp
    src/runtime/host_capture.cpp
    src/runtime/mod_rom_data.cpp
    src/runtime/cartridge_mod_state.cpp
    src/runtime/codebreaker_memory.cpp
    src/runtime/diagnostic_replay.cpp
    src/runtime/save_config.cpp
    src/runtime/bios_hle.cpp
    src/runtime/bios_interrupt_hle.cpp
    src/runtime/generated_dispatch.cpp
    src/runtime/runtime_bus_bridge.cpp
    src/runtime/arm_cpu_bridge.cpp
    src/runtime/overlay_emit.cpp
    src/runtime/overlay_loader.cpp
    src/runtime/overlay_compile.cpp
    # Trusted function-entry hooks are always linked: opted-in generated code
    # must work even when the package catalog itself is disabled.
    src/runtime/mod_function_hooks.cpp
    # Declarative mod cheats: always linked so the runner's frame hook builds
    # in mod-disabled games too (it is then simply never armed).
    src/runtime/codebreaker.cpp
    src/runtime/host_platform.cpp
    src/runtime/touch_input.cpp
    src/runtime/mobile_platform.cpp
    src/runtime/color_lut.cpp
    src/runtime/asset_picker.cpp
    # Production abort stubs for runtime_dispatch_miss +
    # runtime_unimplemented_op. Test binaries that link only
    # gbarecomp_armv4t (not gbarecomp_runtime) supply their own.
    src/runtime/runtime_arm_default_aborts.cpp
    src/runtime/self_heal_cluster.cpp
    # BIOS dispatch/body selection is handled below. Clean checkouts use a
    # tracked empty stub; locally generated BIOS output is selected as a unit.
)
gbarecomp_target_link_host_stack(gbarecomp_runtime INTERFACE)
# Optional bounded cartridge import. Other platforms keep their raw-ROM path.
option(GBARECOMP_ROM_ARCHIVES "Read ZIP/RAR/7z ROM containers with libarchive" OFF)
add_library(gbarecomp_rom_input STATIC src/runtime/rom_input.cpp)
target_link_libraries(gbarecomp_runtime PUBLIC gbarecomp_rom_input)
if(RECOMP_DIAGNOSTICS_REVIEW)
    target_link_libraries(gbarecomp_runtime PUBLIC recomp-diagnostics-core::review)
    target_compile_definitions(gbarecomp_runtime PUBLIC GBARECOMP_DESKTOP_REVIEW=1)
endif()
if(GBARECOMP_ROM_ARCHIVES)
    # Older releases have known RAR5/7z reader faults. Do not silently use an
    # old system decoder when the cartridge importer is enabled.
    find_package(LibArchive 3.8.11 REQUIRED)
    target_link_libraries(gbarecomp_rom_input PUBLIC LibArchive::LibArchive)
    target_compile_definitions(gbarecomp_rom_input PRIVATE GBARECOMP_ROM_ARCHIVES=1)
endif()
if(GBARECOMP_BIOS_IMPLEMENTATION STREQUAL "LLE")
    target_compile_definitions(gbarecomp_runtime PRIVATE GBARECOMP_BIOS_LLE=1)
endif()
if(GBARECOMP_ENABLE_MODS)
    add_executable(codebreaker_memory_tests
        tests/runtime/codebreaker_memory_test.cpp src/runtime/codebreaker.cpp
        src/runtime/codebreaker_memory.cpp src/runtime/cartridge_mod_state.cpp
        src/debug/mod_state.cpp)
    target_include_directories(codebreaker_memory_tests PRIVATE src/runtime src/debug)
    add_test(NAME codebreaker_memory_tests COMMAND codebreaker_memory_tests)
    target_sources(gbarecomp_runtime PRIVATE src/runtime/mod_runtime.cpp)
    target_compile_definitions(gbarecomp_runtime PUBLIC
        GBARECOMP_ENABLE_MODS=1)
    # recomp-ui retains its own compile-time gate in addition to requiring a
    # non-null provider. Only an explicitly opted-in game opens that gate.
    set(RECOMP_UI_ENABLE_MODS ON CACHE BOOL
        "Enable recomp-ui Mods view for this GBA mod-enabled game" FORCE)
endif()

# Keep private BIOS-derived output out of a framework checkout when a game
# supplies a build-local directory. The source-tree default preserves the
# existing standalone workflow.
set(GBARECOMP_GENERATED_BIOS_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/generated_bios"
    CACHE PATH "Directory containing locally generated BIOS recompilation sources")

# When the user has run `gba_recompile --bios`, the recompiled BIOS
# functions live in src/runtime/generated_bios/bios_recompiled.cpp.
# We can't list it unconditionally because the placeholder build
# doesn't have it. Pull it in if present.
if(EXISTS "${GBARECOMP_GENERATED_BIOS_DIR}/bios_recompiled.cpp")
    target_sources(gbarecomp_runtime PRIVATE
        "${GBARECOMP_GENERATED_BIOS_DIR}/bios_dispatch_table.cpp"
        "${GBARECOMP_GENERATED_BIOS_DIR}/bios_recompiled.cpp")
    target_compile_definitions(gbarecomp_runtime PUBLIC
        GBARECOMP_HAVE_BIOS_RECOMP=1)
    if(NOT WIN32)
        # The recompiled BIOS reset vector is named `_start` after its crt0
        # label. On ELF hosts that collides with the process entry symbol from
        # Scrt1.o, so rename the guest symbol consistently across the
        # generated BIOS translation units. PUBLIC keeps any dependent that
        # includes bios_recompiled.h in agreement. Windows entry symbols
        # differ, so the historical name is preserved there.
        target_compile_definitions(gbarecomp_runtime PUBLIC
            _start=gbarecomp_bios_reset_start)
    endif()
    message(STATUS "gbarecomp: BIOS recompiled output present — linking")
else()
    target_sources(gbarecomp_runtime PRIVATE
        src/runtime/generated_bios/bios_dispatch_stub.cpp)
    message(STATUS "gbarecomp: BIOS recompiled output absent — placeholder dispatch only. "
                   "Run `build/gba_recompile.exe --bios bios/gba_bios.bin "
                   "--config bios/gba_bios.toml --out ${GBARECOMP_GENERATED_BIOS_DIR}` "
                   "to populate the selected directory with the audited BIOS configuration.")
endif()
if(GBARECOMP_SCANLINE_IMPLEMENTATION STREQUAL "HLE")
    set_property(SOURCE src/runtime/runtime.cpp APPEND PROPERTY COMPILE_DEFINITIONS GBARECOMP_SCANLINE_HLE=1)
endif()
target_include_directories(gbarecomp_runtime PUBLIC src/runtime)
option(GBARECOMP_WEB_HOST "Build the browser HostWindow backend" OFF)
if(EMSCRIPTEN AND NOT GBARECOMP_WEB_HOST)
    message(FATAL_ERROR
        "Emscripten builds require -DGBARECOMP_WEB_HOST=ON; use "
        "packaging/web/build_web.sh for the supported browser bundle")
endif()
if(GBARECOMP_WEB_HOST AND NOT EMSCRIPTEN)
    message(FATAL_ERROR "GBARECOMP_WEB_HOST requires Emscripten")
endif()
if(EMSCRIPTEN)
    include(cmake/web_host_link_options.cmake)
    gbarecomp_web_host_link_options(GBARECOMP_WEB_HOST_LINK_OPTIONS)
    string(JOIN "\n" GBARECOMP_WEB_HOST_LINK_OPTIONS_RSP
        ${GBARECOMP_WEB_HOST_LINK_OPTIONS})
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/gbarecomp_web_host_link_options.rsp"
        "${GBARECOMP_WEB_HOST_LINK_OPTIONS_RSP}\n")
endif()
if(EMSCRIPTEN AND GBARECOMP_RUNTIME_UI_ROOT)
    message(FATAL_ERROR "The SDL_Renderer2 runtime UI is unavailable on wasm; use the HTML host controls")
endif()
if(GBARECOMP_WEB_HOST)
    target_sources(gbarecomp_runtime PRIVATE src/runtime/host_window_web.cpp)
    target_compile_definitions(gbarecomp_runtime PUBLIC GBARECOMP_WEB_HOST=1)
    message(STATUS "gbarecomp: host_backend=web")
else()
    target_sources(gbarecomp_runtime PRIVATE src/runtime/host_window.cpp)
endif()

target_sources(gbarecomp_runtime PRIVATE src/runtime/hd_gpu_renderer.cpp)

if(GBARECOMP_RUNTIME_UI_ROOT AND
   EXISTS "${GBARECOMP_RUNTIME_UI_ROOT}/src/recomp_runtime_ui.h")
    target_compile_definitions(gbarecomp_runtime PUBLIC GBARECOMP_RUNTIME_UI=1)
    target_include_directories(gbarecomp_runtime PUBLIC
        "${GBARECOMP_RUNTIME_UI_ROOT}/src"
        "${GBARECOMP_RUNTIME_UI_ROOT}/src/common"
        "${GBARECOMP_RUNTIME_UI_ROOT}/src/third_party/imgui"
        "${GBARECOMP_RUNTIME_UI_ROOT}/src/third_party/imgui/backends")
    if(GBARECOMP_ENABLE_MODS AND
       EXISTS "${GBARECOMP_RUNTIME_UI_ROOT}/src/recomp_launcher.h")
        target_compile_definitions(gbarecomp_runtime PRIVATE
            GBARECOMP_MOD_UI=1)
    endif()
    if(GBARECOMP_SDL2_OK)
        if(EXISTS "${GBARECOMP_RUNTIME_UI_ROOT}/src/consoles/gba/gba_pad_binds.h")
            target_sources(gbarecomp_runtime PRIVATE
                "${GBARECOMP_RUNTIME_UI_ROOT}/src/common/pad_binds.c")
            target_compile_definitions(gbarecomp_runtime PRIVATE GBARECOMP_GBA_PAD_BINDS=1)
        endif()
        # The runtime owns the SDL_Renderer2 adapter; the game's existing
        # game_launcher_ui target supplies the one shared ImGui core and SDL2
        # platform backend. The central helper is idempotent, preventing
        # duplicate renderer-backend symbols.
        set(RECOMP_UI_ROOT "${GBARECOMP_RUNTIME_UI_ROOT}")
        include("${GBARECOMP_RUNTIME_UI_ROOT}/recomp_ui.cmake")
        recomp_target_runtime_ui_sdlrenderer2(gbarecomp_runtime)
    endif()
endif()
# Keep runtime compilation out of distributed builds and review candidates,
# even if a developer has an environment override on the machine.
if(NOT GBARECOMP_BUILD_PROFILE STREQUAL quick)
    set_property(SOURCE src/runtime/overlay_loader.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS GBARECOMP_PRECOMPILED_ONLY=1)
    set(GBARECOMP_SELFHEAL_RECOMPILE_DEFAULT OFF)
endif()
target_compile_definitions(gbarecomp_runtime PRIVATE
    GBARECOMP_SRC_DIR="."
    GBARECOMP_SELFHEAL_RECOMPILE_DEFAULT=$<BOOL:${GBARECOMP_SELFHEAL_RECOMPILE_DEFAULT}>)
target_link_libraries(gbarecomp_runtime PUBLIC
    gbarecomp_gba gbarecomp_debug gbarecomp_recompile_core
    gbarecomp_heal_gate)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The runtime itself owns worker threads and dlopen. Consumers that omit
    # the launcher must not rely on its unrelated transitive dependencies.
    find_package(Threads REQUIRED)
    target_link_libraries(gbarecomp_runtime PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
endif()
set_property(TARGET gbarecomp_runtime PROPERTY POSITION_INDEPENDENT_CODE ON)
if(GBARECOMP_SDL2_OK)
    target_compile_definitions(gbarecomp_runtime PUBLIC GBARECOMP_HAVE_SDL2)
    # Use plain -I (not -isystem) for SDL2 headers. -isystem on a path
    # that overlaps libstdc++'s search ordering breaks
    # `#include_next <stdlib.h>`.
    target_include_directories(gbarecomp_runtime PUBLIC ${SDL2_INCLUDE_DIRS})
    target_link_libraries(gbarecomp_runtime PUBLIC ${SDL2_LIBRARIES})
    if(ANDROID)
        target_link_libraries(gbarecomp_runtime PRIVATE recomp::platform)
    endif()
endif()
if(WIN32 OR MSYS)
    # asset_picker uses GetOpenFileNameA (comdlg32) and MessageBoxA (user32).
    # host_platform's FramePacer uses timeBeginPeriod/timeEndPeriod (winmm).
    target_link_libraries(gbarecomp_runtime PUBLIC comdlg32 user32 winmm)
endif()

# ─────────────────────────────────────────────────────────────────────────────
# debug — TCP server + always-on ring buffers + snapshot. Always built.
# ─────────────────────────────────────────────────────────────────────────────
add_library(gbarecomp_debug STATIC
    src/debug/tcp_debug_server.cpp
    src/debug/trace_ring.cpp
    src/debug/file_replace.cpp
    src/debug/snapshot.cpp
    src/debug/replay_writer.cpp
    src/debug/mod_state.cpp
    src/debug/ws_provenance.cpp
    src/debug/ws_sidecar.cpp
    # First-divergence co-sim engine + full-state hash. Empty TUs unless
    # GBA_COSIM is defined (guarded internally), so safe in the normal build.
    src/debug/cosim.cpp
    src/debug/cosim_state.cpp
)
target_include_directories(gbarecomp_debug PUBLIC src/debug)
# ws_provenance.cpp + cosim_state.cpp consult the active bus via runtime_bus_bridge.h.
target_include_directories(gbarecomp_debug PRIVATE src/runtime)
target_link_libraries(gbarecomp_debug PUBLIC gbarecomp_gba)
set_property(TARGET gbarecomp_debug PROPERTY POSITION_INDEPENDENT_CODE ON)
# Engine revision stamped into diagnostic replays (docs/DIAGNOSTIC_REPLAY.md),
# regenerated every build so a replay always names the compiled engine.
# Release scripts building from a copied tree without .git set
# GBARECOMP_ENGINE_REVISION explicitly.
set(GBARECOMP_ENGINE_REVISION "" CACHE STRING
    "Override the engine revision recorded in diagnostic replays")
set(GBARECOMP_REVISION_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/gbarecomp_generated/engine_revision.h")
add_custom_target(gbarecomp_engine_revision ALL
    COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}
        -DOUT=${GBARECOMP_REVISION_HEADER}
        -DOVERRIDE=${GBARECOMP_ENGINE_REVISION}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/engine_revision.cmake
    BYPRODUCTS ${GBARECOMP_REVISION_HEADER}
    COMMENT "gbarecomp engine revision")
add_dependencies(gbarecomp_runtime gbarecomp_engine_revision)
target_include_directories(gbarecomp_runtime PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/gbarecomp_generated")
if(WIN32 OR MSYS)
    target_link_libraries(gbarecomp_debug PUBLIC ws2_32)
endif()
# Propagate GBA_COSIM PUBLIC so the cosim files here, the runtime_tick hook in
# gbarecomp_runtime, and runtime.cpp's cosim_init() all compile the oracle in.
if(GBA_COSIM)
    target_compile_definitions(gbarecomp_debug PUBLIC GBA_COSIM)
    message(STATUS "gbarecomp: GBA_COSIM ON — first-divergence oracle compiled in")
endif()

# ─────────────────────────────────────────────────────────────────────────────
# tools — small CLI utilities. Each is a separate executable.
# ─────────────────────────────────────────────────────────────────────────────
# Console adapters retain serialization, device ownership, policies and guest
# scheduling; these providers own the repeated host mechanisms.
target_link_libraries(gbarecomp_runtime PUBLIC recomp_mod_core recomp_persistence_core
    gbarecomp_shared_audio_headers recomp_input_core retro_presentation recomp_diagnostics_core)
target_link_libraries(gbarecomp_debug PUBLIC recomp_diagnostics_core recomp_persistence_core)

function(add_gbarecomp_runtime_stack_test target_name source_file)
    add_executable(${target_name}
        ${source_file}
        tools/bios_smoke/dispatch_stub.cpp)
    target_include_directories(${target_name} PRIVATE src/debug)
    target_link_gbarecomp_runtime_stack(${target_name})
    add_test(NAME ${target_name} COMMAND ${target_name})
endfunction()

if(NOT GBARECOMP_EMBEDDED)
    include(cmake/GbaLinkProbe.cmake)
endif()

add_executable(gba_scan tools/gba_scan/main.cpp)
target_link_libraries(gba_scan PRIVATE gbarecomp_armv4t gbarecomp_gba)

# A local toml++ checkout remains useful for offline development, but it is
# intentionally ignored.  Fresh clones/worktrees must still be able to build
# gba_recompile, so the pinned upstream dependency is cloned into the build tree
# when the local single-header checkout is absent.
#
# The clone is a build step of the three targets that include toml++, not a
# configure step: only gba_recompile and its config tests parse TOML, and a game
# project that adds gbarecomp to build its runtime must configure and build
# without network (Flatpak sandboxes, offline machines). Passing
# -DGBARECOMP_TOMLPP_INCLUDE_DIR=<dir> also builds the recompiler offline.
find_path(GBARECOMP_TOMLPP_INCLUDE_DIR
    NAMES toml.hpp
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/tomlpp"
    NO_DEFAULT_PATH)
set(GBARECOMP_TOMLPP_DEPENDENCY "")
if(NOT GBARECOMP_TOMLPP_INCLUDE_DIR)
    include(ExternalProject)
    set(_gbarecomp_tomlpp_src "${CMAKE_CURRENT_BINARY_DIR}/_deps/tomlplusplus-src")
    ExternalProject_Add(gbarecomp_tomlplusplus
        GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
        GIT_TAG 30172438cee64926dc41fdd9c11fb3ba5b2ba9de
        SOURCE_DIR "${_gbarecomp_tomlpp_src}"
        UPDATE_DISCONNECTED TRUE
        CONFIGURE_COMMAND ""
        BUILD_COMMAND ""
        INSTALL_COMMAND ""
        TEST_COMMAND ""
        EXCLUDE_FROM_ALL TRUE)
    set(GBARECOMP_TOMLPP_INCLUDE_DIR "${_gbarecomp_tomlpp_src}")
    set(GBARECOMP_TOMLPP_DEPENDENCY gbarecomp_tomlplusplus)
    message(STATUS
        "gbarecomp: toml++ v3.4.0 is fetched when gba_recompile is built")
else()
    message(STATUS
        "gbarecomp: using local toml++ at ${GBARECOMP_TOMLPP_INCLUDE_DIR}")
endif()

add_executable(gba_recompile
    tools/gba_recompile/main.cpp
    tools/gba_recompile/config.cpp)
target_include_directories(gba_recompile PRIVATE
    tools/gba_recompile
    src/armv4t
    "${GBARECOMP_TOMLPP_INCLUDE_DIR}")
if(GBARECOMP_TOMLPP_DEPENDENCY)
    add_dependencies(gba_recompile ${GBARECOMP_TOMLPP_DEPENDENCY})
endif()
target_link_libraries(gba_recompile PRIVATE
    gbarecomp_recompile_core gbarecomp_armv4t gbarecomp_gba)

if(GBARECOMP_EMBEDDED)
    target_sources(gbarecomp_runtime PRIVATE src/runtime/joyboot.cpp)
    add_library(gbarecomp::embedded ALIAS gbarecomp_runtime)
    include(cmake/GbaMultiboot.cmake)
    if(GBARECOMP_MULTIBOOT_DIR)
        if(NOT GBARECOMP_SDL2_OK OR NOT GBARECOMP_NATIVE_DRAW_JOBS)
            message(FATAL_ERROR "Embedded multiboot windows require SDL2 and the native GPU renderer")
        endif()
        gbarecomp_add_multiboot(gbarecomp_client "${GBARECOMP_MULTIBOOT_DIR}")
        add_library(gbarecomp_host SHARED src/runtime/gba_host.cpp)
        target_link_gbarecomp_runtime_stack(gbarecomp_host gbarecomp_client)
        if(GBARECOMP_LINK_CARTRIDGE STREQUAL "gcmb")
            gbarecomp_add_multiboot(gbarecomp_alternate "${GBARECOMP_MULTIBOOT_DIR}" alternate)
            target_link_libraries(gbarecomp_host PRIVATE gbarecomp_alternate)
            set(alt "${GBARECOMP_MULTIBOOT_DIR}/alternate.bin")
            file(SHA1 "${alt}" alt_sha1)
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${alt}")
            target_compile_definitions(gbarecomp_host PRIVATE GBARECOMP_ALTERNATE_SHA1="${alt_sha1}")
            if(DEFINED GBARECOMP_LINK_STREAM_OFFSET)
                if(NOT GBARECOMP_LINK_STREAM_OFFSET MATCHES "^[0-9]+$" OR
                   NOT GBARECOMP_LINK_CODE MATCHES "^[0-9]+$")
                    message(FATAL_ERROR "Disc downloads require a numeric stream offset and console code")
                endif()
                target_compile_definitions(gbarecomp_host PRIVATE
                    GBARECOMP_LINK_STREAM_OFFSET=${GBARECOMP_LINK_STREAM_OFFSET}u
                    GBARECOMP_LINK_CODE=${GBARECOMP_LINK_CODE}u)
            endif()
        endif()
        if(GBARECOMP_LINK_CARTRIDGE STREQUAL "e-reader")
            target_compile_definitions(gbarecomp_host PRIVATE GBARECOMP_EREADER=1)
            # The embedded SDL2 handheld needs only the software runtime overlay.
            # Do not link the console launcher's SDL3 or ImGui backend here.
            target_include_directories(gbarecomp_host PRIVATE "${GBARECOMP_READER_UI_ROOT}/src")
            target_sources(gbarecomp_host PRIVATE
                "${GBARECOMP_READER_UI_ROOT}/src/common/recomp_runtime_ui.c"
                "${GBARECOMP_READER_UI_ROOT}/src/common/launcher_theme_overrides.c")
        endif()
        target_include_directories(gbarecomp_host PUBLIC src/runtime)
        file(SHA1 "${GBARECOMP_MULTIBOOT_DIR}/program.bin" program_sha1)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GBARECOMP_MULTIBOOT_DIR}/program.bin")
        target_compile_definitions(gbarecomp_host PRIVATE SDL_MAIN_HANDLED
            GBARECOMP_PROGRAM_SHA1="${program_sha1}")
        set_target_properties(gbarecomp_host PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON PREFIX "")
    endif()
    return()
endif()

# The decomp symbol importer is tools/symbol_import/import_decomp_symbols.py
# (a standalone Python tool that reads readelf/link-map text and writes the
# TSV + overlay TOML gba_recompile consumes). It replaced a C++ stub that only
# printed "stub", so there is no executable to build here. See
# docs/SYMBOL_OVERLAY.md.

# test_rom_runner — direct-boots a recompiled jsmolka gba-suite test
# ROM and reports r12 at exit. Two targets per ROM (ARM + THUMB):
# each ROM is recompiled at build time via gba_recompile and linked
# into its own runner exe. Output is the test_rom_runner main
# (shared) + the per-ROM generated body.

set(GBA_SUITE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/gba_suite)

# Recompile arm.gba at build time.
set(TEST_ROM_ARM_OUTDIR ${CMAKE_CURRENT_BINARY_DIR}/test_rom_arm_gen)
set(TEST_ROM_ARM_DISPATCH ${TEST_ROM_ARM_OUTDIR}/dispatch_table.cpp)
set(TEST_ROM_ARM_BODIES
    ${TEST_ROM_ARM_OUTDIR}/recompiled_000.cpp
    ${TEST_ROM_ARM_OUTDIR}/recompiled_001.cpp)
set(TEST_ROM_ARM_HEADER   ${TEST_ROM_ARM_OUTDIR}/recompiled.h)
file(MAKE_DIRECTORY ${TEST_ROM_ARM_OUTDIR})

if(EXISTS ${GBA_SUITE_ROOT}/arm/arm.gba)
    add_custom_command(
        OUTPUT  ${TEST_ROM_ARM_DISPATCH} ${TEST_ROM_ARM_BODIES}
                ${TEST_ROM_ARM_HEADER}
        COMMAND $<TARGET_FILE:gba_recompile>
                --rom ${GBA_SUITE_ROOT}/arm/arm.gba
                --entry 0x080000C0
                --codegen-shards 2
                --out ${TEST_ROM_ARM_OUTDIR}
        DEPENDS gba_recompile
                ${GBA_SUITE_ROOT}/arm/arm.gba
        COMMENT "Recompiling gba-suite arm.gba"
        VERBATIM
    )

    add_executable(test_rom_arm
        tools/test_rom_runner/main.cpp
        ${TEST_ROM_ARM_DISPATCH}
        ${TEST_ROM_ARM_BODIES}
    )
    target_include_directories(test_rom_arm PRIVATE
        ${TEST_ROM_ARM_OUTDIR}
        src/armv4t)
    target_link_gbarecomp_runtime_stack(test_rom_arm)
    add_test(NAME test_rom_arm COMMAND test_rom_arm
        ${GBA_SUITE_ROOT}/arm/arm.gba)
else()
    message(STATUS "gbarecomp: gba-suite arm.gba not found; "
                   "skipping test_rom_arm target")
endif()

# Recompile thumb.gba at build time.
set(TEST_ROM_THUMB_OUTDIR ${CMAKE_CURRENT_BINARY_DIR}/test_rom_thumb_gen)
set(TEST_ROM_THUMB_DISPATCH ${TEST_ROM_THUMB_OUTDIR}/dispatch_table.cpp)
set(TEST_ROM_THUMB_BODIES
    ${TEST_ROM_THUMB_OUTDIR}/recompiled_000.cpp
    ${TEST_ROM_THUMB_OUTDIR}/recompiled_001.cpp)
set(TEST_ROM_THUMB_HEADER   ${TEST_ROM_THUMB_OUTDIR}/recompiled.h)
file(MAKE_DIRECTORY ${TEST_ROM_THUMB_OUTDIR})

if(EXISTS ${GBA_SUITE_ROOT}/thumb/thumb.gba)
    add_custom_command(
        OUTPUT  ${TEST_ROM_THUMB_DISPATCH} ${TEST_ROM_THUMB_BODIES}
                ${TEST_ROM_THUMB_HEADER}
        COMMAND $<TARGET_FILE:gba_recompile>
                --rom ${GBA_SUITE_ROOT}/thumb/thumb.gba
                --entry 0x080000C0
                --codegen-shards 2
                --out ${TEST_ROM_THUMB_OUTDIR}
        DEPENDS gba_recompile
                ${GBA_SUITE_ROOT}/thumb/thumb.gba
        COMMENT "Recompiling gba-suite thumb.gba"
        VERBATIM
    )

    add_executable(test_rom_thumb
        tools/test_rom_runner/main.cpp
        ${TEST_ROM_THUMB_DISPATCH}
        ${TEST_ROM_THUMB_BODIES}
    )
    target_include_directories(test_rom_thumb PRIVATE
        ${TEST_ROM_THUMB_OUTDIR}
        src/armv4t)
    target_link_gbarecomp_runtime_stack(test_rom_thumb)
    add_test(NAME test_rom_thumb COMMAND test_rom_thumb
        ${GBA_SUITE_ROOT}/thumb/thumb.gba)
else()
    message(STATUS "gbarecomp: gba-suite thumb.gba not found; "
                   "skipping test_rom_thumb target")
endif()

# bios_smoke — Phase 2.1 canary. Loads bios/gba_bios.bin, runs the
# interpreter from PC=0 for N instructions, prints a trace.
add_executable(bios_smoke tools/bios_smoke/main.cpp
                          tools/bios_smoke/dispatch_stub.cpp)
target_link_gbarecomp_runtime_stack(bios_smoke)
if(WIN32 OR MSYS)
    target_link_libraries(bios_smoke PRIVATE ws2_32)
endif()

# ─────────────────────────────────────────────────────────────────────────────
# tests — per-subsystem. Run with ctest.
# ─────────────────────────────────────────────────────────────────────────────
enable_testing()

# The loader consumes the exact asset snapshot validated by the picker.
add_executable(boot_asset_tests
    tests/runtime/boot_asset_test.cpp src/runtime/asset_picker.cpp
    src/runtime/host_platform.cpp
    src/gba/gba_bios.cpp src/gba/sha1.cpp src/gba/crc32.cpp)
target_include_directories(boot_asset_tests PRIVATE src)
target_link_libraries(boot_asset_tests PRIVATE gbarecomp_rom_input)
# A broken cache regression must fail rather than open a native picker in CI.
target_compile_definitions(boot_asset_tests PRIVATE GBARECOMP_TEST_NO_ASSET_DIALOGS=1)
if(WIN32)
    target_link_libraries(boot_asset_tests PRIVATE comdlg32 user32 winmm)
endif()
add_test(NAME boot_asset_tests COMMAND boot_asset_tests)
if(GBARECOMP_ROM_ARCHIVES)
    add_executable(rom_input_tests tests/runtime/rom_input_test.cpp
        src/runtime/asset_picker.cpp src/runtime/host_platform.cpp
        src/gba/sha1.cpp src/gba/crc32.cpp)
    target_include_directories(rom_input_tests PRIVATE src)
    target_compile_definitions(rom_input_tests PRIVATE GBARECOMP_TEST_NO_ASSET_DIALOGS=1)
    target_link_libraries(rom_input_tests PRIVATE gbarecomp_rom_input)
    if(WIN32)
        target_link_libraries(rom_input_tests PRIVATE comdlg32 user32 winmm)
    endif()
    add_test(NAME rom_input_tests COMMAND rom_input_tests
        "${CMAKE_CURRENT_BINARY_DIR}/rom-input-fixture")
endif()

add_executable(link_tests tests/link/test_main.cpp
    tests/heal_gate/runtime_stubs.cpp src/runtime/multiplayer_config.cpp)
target_include_directories(link_tests PRIVATE src/runtime)
target_link_libraries(link_tests PRIVATE gbarecomp_gba)
add_test(NAME link_tests COMMAND link_tests)

# Browser protocol tests exercise the production JS with controlled host APIs.
# Node is optional; native engine builds do not require browser tooling.
find_program(GBARECOMP_NODE_EXECUTABLE NAMES node nodejs)
if(GBARECOMP_NODE_EXECUTABLE)
    foreach(web_test IN ITEMS host_unit host_lifecycle host_input host_touch audio_worklet
                              save_mount save_bootstrap asset_store bootstrap)
        add_test(NAME web_${web_test}_tests
            COMMAND ${GBARECOMP_NODE_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/${web_test}_test.js)
        set_tests_properties(web_${web_test}_tests PROPERTIES TIMEOUT 15)
    endforeach()
    add_test(NAME web_config_bootstrap_tests
        COMMAND ${GBARECOMP_NODE_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/tests/web_config_bootstrap_test.js)
endif()
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME consumer_tools_contract
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools -p test_consumer_*.py)
    add_test(NAME consumer_notice_contract
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_collect_licenses.py)
    add_test(NAME web_runtime_config_tests
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/tests/test_web_runtime_config.py)
endif()

# Portable packaging generation is a Unix-only shell path. Register its smoke
# test when the small validation toolchain is available, while keeping ordinary
# engine builds independent of packaging-only host packages.
if(UNIX)
    find_program(GBARECOMP_BASH_EXECUTABLE bash)
    find_program(GBARECOMP_DESKTOP_FILE_VALIDATE desktop-file-validate)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(GBARECOMP_BASH_EXECUTABLE AND GBARECOMP_DESKTOP_FILE_VALIDATE
            AND Python3_Interpreter_FOUND)
        execute_process(
            COMMAND ${Python3_EXECUTABLE} -c "import yaml"
            RESULT_VARIABLE GBARECOMP_PYYAML_RESULT
            OUTPUT_QUIET ERROR_QUIET)
        if(GBARECOMP_PYYAML_RESULT EQUAL 0)
            add_test(NAME packaging_generation_checks
                COMMAND ${CMAKE_COMMAND} -E env
                    PYTHON=${Python3_EXECUTABLE}
                    ${GBARECOMP_BASH_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/tests/test_generation.sh)
        endif()
    endif()
endif()

if(GBARECOMP_ENABLE_MODS)
    add_executable(cartridge_mod_state_tests
        tests/mod_runtime/cartridge_state_test.cpp
        src/runtime/cartridge_mod_state.cpp src/debug/mod_state.cpp)
    target_include_directories(cartridge_mod_state_tests PRIVATE src/runtime src/debug)
    add_test(NAME cartridge_mod_state_tests COMMAND cartridge_mod_state_tests)
    add_executable(mod_rom_data_tests
        tests/mod_runtime/rom_data_test.cpp
        src/runtime/mod_rom_data.cpp src/gba/sha1.cpp)
    target_include_directories(mod_rom_data_tests PRIVATE src/runtime src/gba)
    add_test(NAME mod_rom_data_tests COMMAND mod_rom_data_tests)
    add_executable(mod_runtime_tests
        tests/mod_runtime/test_main.cpp
        # The runtime's foreign-background publication API owns only the
        # pointer lifetime.  Keep this unit target independent of the full
        # PPU by providing its otherwise PPU-owned storage symbol.
        tests/mod_runtime/ppu_provider_stub.cpp
        src/runtime/mod_runtime.cpp
        src/runtime/codebreaker.cpp
        src/runtime/mod_function_hooks.cpp
        src/runtime/asset_picker.cpp
        src/runtime/host_platform.cpp
        src/gba/mod_audio.cpp
        src/gba/crc32.cpp
        src/gba/sha1.cpp)
    target_include_directories(mod_runtime_tests PRIVATE
        src/runtime src/gba src/armv4t)
    target_link_libraries(mod_runtime_tests PRIVATE gbarecomp_rom_input)
    if(GBARECOMP_ROM_ARCHIVES)
        target_compile_definitions(mod_runtime_tests PRIVATE GBARECOMP_TEST_ROM_ARCHIVES=1)
    endif()
    if(WIN32 OR MSYS)
        target_link_libraries(mod_runtime_tests PRIVATE comdlg32 user32 winmm)
    endif()
    add_test(NAME mod_runtime_tests COMMAND mod_runtime_tests)
    if(EXISTS "${GBARECOMP_RUNTIME_UI_ROOT}/src/recomp_launcher.h")
        add_executable(mod_resource_ui_tests
            tests/mod_runtime/resource_ui_test.cpp
            tests/mod_runtime/ppu_provider_stub.cpp
            src/runtime/codebreaker.cpp src/runtime/mod_function_hooks.cpp
            src/runtime/asset_picker.cpp src/runtime/host_platform.cpp
            src/gba/mod_audio.cpp src/gba/crc32.cpp src/gba/sha1.cpp)
        target_compile_definitions(mod_resource_ui_tests PRIVATE
            GBARECOMP_MOD_UI=1 GBARECOMP_TEST_NO_ASSET_DIALOGS=1)
        target_include_directories(mod_resource_ui_tests PRIVATE
            src/runtime src/gba src/armv4t "${GBARECOMP_RUNTIME_UI_ROOT}/src")
        target_link_libraries(mod_resource_ui_tests PRIVATE gbarecomp_rom_input)
        if(WIN32 OR MSYS)
            target_link_libraries(mod_resource_ui_tests PRIVATE comdlg32 user32 winmm)
        endif()
        add_test(NAME mod_resource_ui_tests COMMAND mod_resource_ui_tests)
        add_executable(mod_diagnostics_ui_tests
            tests/mod_runtime/diagnostics_ui_test.cpp
            tests/mod_runtime/ppu_provider_stub.cpp
            src/runtime/codebreaker.cpp src/runtime/mod_function_hooks.cpp
            src/runtime/asset_picker.cpp src/runtime/host_platform.cpp
            src/gba/mod_audio.cpp src/gba/crc32.cpp src/gba/sha1.cpp)
        target_compile_definitions(mod_diagnostics_ui_tests PRIVATE
            GBARECOMP_MOD_UI=1 GBARECOMP_TEST_NO_ASSET_DIALOGS=1)
        target_include_directories(mod_diagnostics_ui_tests PRIVATE
            src/runtime src/gba src/armv4t "${GBARECOMP_RUNTIME_UI_ROOT}/src")
        target_link_libraries(mod_diagnostics_ui_tests PRIVATE gbarecomp_rom_input)
        if(WIN32 OR MSYS)
            target_link_libraries(mod_diagnostics_ui_tests PRIVATE comdlg32 user32 winmm)
        endif()
        add_test(NAME mod_diagnostics_ui_tests COMMAND mod_diagnostics_ui_tests)
    endif()
endif()

add_executable(codebreaker_tests
    tests/runtime/codebreaker_test.cpp
    src/runtime/codebreaker.cpp)
target_include_directories(codebreaker_tests PRIVATE src/runtime)
add_test(NAME codebreaker_tests COMMAND codebreaker_tests)

add_executable(mod_audio_tests
    tests/mod_audio/test_main.cpp
    src/gba/mod_audio.cpp)
target_include_directories(mod_audio_tests PRIVATE src/gba)
add_test(NAME mod_audio_tests COMMAND mod_audio_tests)

add_executable(suspend_guard_tests tests/runtime/suspend_guard_test.cpp src/gba/sha1.cpp)
target_include_directories(suspend_guard_tests PRIVATE src/runtime)
add_test(NAME suspend_guard_tests COMMAND suspend_guard_tests)

add_executable(file_replace_tests tests/debug/file_replace_test.cpp)
target_link_libraries(file_replace_tests PRIVATE gbarecomp_debug)
add_test(NAME file_replace_tests COMMAND file_replace_tests)

add_executable(mod_state_tests tests/mod_state/test_main.cpp)
target_include_directories(mod_state_tests PRIVATE src/debug)
target_link_libraries(mod_state_tests PRIVATE gbarecomp_debug)
add_test(NAME mod_state_tests COMMAND mod_state_tests)

add_test(NAME runtime_monolith_guard
    COMMAND ${CMAKE_COMMAND}
        -DGBARECOMP_RUNTIME_CMAKE=${CMAKE_CURRENT_BINARY_DIR}/runtime.cmake
        -DGBARECOMP_TEST_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/runtime_monolith_guard
        -DGBARECOMP_TEST_BINARY=${CMAKE_CURRENT_BINARY_DIR}/runtime_monolith_guard_test
        -DGBARECOMP_TEST_GENERATOR=${CMAKE_GENERATOR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/assert_runtime_monolith_guard.cmake)

add_executable(decoder_smoke tests/armv4t/decoder_smoke.cpp)
target_link_libraries(decoder_smoke PRIVATE gbarecomp_armv4t)
add_test(NAME decoder_smoke COMMAND decoder_smoke)

# Runtime address->name resolvers (function map + imported data-symbol map).
add_executable(symbol_lookup_smoke tests/armv4t/symbol_lookup_smoke.cpp)
target_link_libraries(symbol_lookup_smoke PRIVATE gbarecomp_armv4t)
add_test(NAME symbol_lookup_smoke COMMAND symbol_lookup_smoke)

# Overlay-config merge contract. Compiles config.cpp directly: it belongs to
# the gba_recompile tool rather than a library, and the test drives its public
# entry points (load_config / load_config_overlay) through real TOML files.
add_executable(config_overlay_smoke
    tests/recompile/config_overlay_smoke.cpp
    tools/gba_recompile/config.cpp)
target_include_directories(config_overlay_smoke PRIVATE
    tools/gba_recompile
    src/armv4t
    "${GBARECOMP_TOMLPP_INCLUDE_DIR}")
target_link_libraries(config_overlay_smoke PRIVATE
    gbarecomp_recompile_core gbarecomp_armv4t gbarecomp_gba)
if(GBARECOMP_TOMLPP_DEPENDENCY)
    add_dependencies(config_overlay_smoke ${GBARECOMP_TOMLPP_DEPENDENCY})
endif()
add_test(NAME config_overlay_smoke COMMAND config_overlay_smoke)

# Decomp symbol importer: synthetic readelf + link-map fixtures through
# tools/symbol_import/import_decomp_symbols.py, compared against goldens.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME symbol_import_golden
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/symbol_import/run_golden.py")
else()
    message(STATUS
        "gbarecomp: no Python3 interpreter; skipping symbol_import_golden")
endif()

add_executable(function_finder_tests tests/recompile/function_finder_test.cpp)
target_link_libraries(function_finder_tests PRIVATE gbarecomp_recompile_core)
add_test(NAME function_finder_tests COMMAND function_finder_tests)

add_executable(ram_templates_tests tests/recompile/ram_templates_test.cpp)
target_link_libraries(ram_templates_tests PRIVATE gbarecomp_recompile_core)
add_test(NAME ram_templates_tests COMMAND ram_templates_tests)

add_executable(runtime_coverage_tests tests/runtime/runtime_coverage_test.cpp)
# This small fixture does not pull run_game; rescan runtime after armv4t so
# one-pass archive linkers can find the runtime-owned BIOS dispatch table.
target_link_libraries(runtime_coverage_tests PRIVATE
    gbarecomp_runtime gbarecomp_armv4t gbarecomp_runtime)
if(GBARECOMP_EXECUTION_PROFILE STREQUAL qa-stop)
    if(Python3_Interpreter_FOUND)
        add_test(NAME qa_stop_interpreter_tests COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/runtime/qa_stop_interpreter_test.py"
            "$<TARGET_FILE:runtime_coverage_tests>")
    endif()
else()
    add_test(NAME runtime_coverage_tests COMMAND runtime_coverage_tests)
endif()

add_executable(link_branch_tests tests/recompile/link_branch_test.cpp)
target_link_libraries(link_branch_tests PRIVATE gbarecomp_recompile_core)
add_test(NAME link_branch_tests COMMAND link_branch_tests)

add_executable(codegen_shards_tests tests/recompile/codegen_shards_test.cpp)
target_link_libraries(codegen_shards_tests PRIVATE gbarecomp_recompile_core)
add_test(NAME codegen_shards_tests COMMAND codegen_shards_tests)

add_executable(recompile_config_tests
    tests/recompile/config_test.cpp
    tools/gba_recompile/config.cpp)
target_include_directories(recompile_config_tests PRIVATE
    tools/gba_recompile src/recompile src/armv4t
    "${GBARECOMP_TOMLPP_INCLUDE_DIR}")
target_link_libraries(recompile_config_tests PRIVATE gbarecomp_gba)
if(GBARECOMP_TOMLPP_DEPENDENCY)
    add_dependencies(recompile_config_tests ${GBARECOMP_TOMLPP_DEPENDENCY})
endif()
add_test(NAME recompile_config_tests COMMAND recompile_config_tests)

add_executable(audio_drc_tests tests/runtime/audio_drc_test.cpp)
target_include_directories(audio_drc_tests PRIVATE src/runtime)
add_test(NAME audio_drc_tests COMMAND audio_drc_tests)
add_executable(audio_dc_blocker_tests tests/runtime/audio_dc_blocker_test.cpp)
target_include_directories(audio_dc_blocker_tests PRIVATE src/runtime)
add_test(NAME audio_dc_blocker_tests COMMAND audio_dc_blocker_tests)

# Independent whole-bridge oracle producer. Build explicitly and use --emit
# against a separately built reference to compare PCM and pointer-free state.
add_executable(audio_drc_window_corpus EXCLUDE_FROM_ALL
    tests/runtime/audio_drc_window_corpus.c)
target_include_directories(audio_drc_window_corpus PRIVATE src/runtime)
if(NOT WIN32)
    target_link_libraries(audio_drc_window_corpus PRIVATE m)
endif()

add_executable(audio_playback_tests tests/runtime/audio_playback_test.cpp)
target_compile_definitions(audio_playback_tests PRIVATE
    GBARECOMP_TEST_DEVICE_AUDIO_WINDOWS=1)
target_include_directories(audio_playback_tests PRIVATE src/debug)
target_link_libraries(audio_playback_tests PRIVATE gbarecomp_gba)
add_test(NAME audio_playback_tests COMMAND audio_playback_tests)

add_executable(web_audio_dsp_tests
    tests/runtime/web_audio_dsp_test.cpp
    src/runtime/host_web_audio_dsp.cpp)
target_include_directories(web_audio_dsp_tests PRIVATE src/runtime)
add_test(NAME web_audio_dsp_tests COMMAND web_audio_dsp_tests)

add_executable(color_lut_tests
    tests/runtime/color_lut_test.cpp
    src/runtime/color_lut.cpp)
target_include_directories(color_lut_tests PRIVATE src/runtime)
add_test(NAME color_lut_tests COMMAND color_lut_tests)
if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
    add_test(NAME netplay_optimization_identity
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/netplay/optimization_identity_test.py"
            --cmake "${CMAKE_COMMAND}" --generator "${CMAKE_GENERATOR}"
            --compiler "${CMAKE_CXX_COMPILER}" --make-program "${CMAKE_MAKE_PROGRAM}"
            --output "${CMAKE_CURRENT_BINARY_DIR}/optimization-identity-test")
endif()
if(GBARECOMP_SDL2_OK)
    add_executable(stereo_audio_stream_tests tests/runtime/stereo_audio_stream_test.cpp)
    target_include_directories(stereo_audio_stream_tests PRIVATE src/runtime ${SDL2_INCLUDE_DIRS})
    target_link_libraries(stereo_audio_stream_tests PRIVATE ${SDL2_LIBRARIES})
    add_test(NAME stereo_audio_stream_tests COMMAND stereo_audio_stream_tests)
    # A standalone SDK fixture: title-supplied ImGui/launcher libraries are
    # intentionally unnecessary for exercising the host audio implementation.
    if(NOT GBARECOMP_RUNTIME_UI_ROOT)
        add_executable(host_stereo_tests tests/runtime/host_stereo_test.cpp tools/bios_smoke/dispatch_stub.cpp)
        target_include_directories(host_stereo_tests PRIVATE src/debug ${SDL2_INCLUDE_DIRS})
        target_link_gbarecomp_runtime_stack(host_stereo_tests)
        add_test(NAME host_stereo_tests COMMAND host_stereo_tests "${CMAKE_CURRENT_BINARY_DIR}/host-stereo-test")
        set_tests_properties(host_stereo_tests PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    add_executable(presentation_upload_tests
        tests/runtime/presentation_upload_test.cpp src/runtime/color_lut.cpp)
    target_include_directories(presentation_upload_tests PRIVATE src/runtime ${SDL2_INCLUDE_DIRS})
    target_link_libraries(presentation_upload_tests PRIVATE ${SDL2_LIBRARIES})
    add_test(NAME presentation_upload_tests COMMAND presentation_upload_tests)
endif()

add_executable(diagnostic_capture_tests tests/runtime/diagnostic_capture_test.cpp)
target_include_directories(diagnostic_capture_tests PRIVATE src/gba src/runtime src/armv4t)
target_link_libraries(diagnostic_capture_tests PRIVATE gbarecomp_gba)
add_test(NAME diagnostic_capture_tests_disabled COMMAND diagnostic_capture_tests --disabled)
add_test(NAME diagnostic_capture_tests_enabled COMMAND diagnostic_capture_tests --enabled)

# Diagnostic replay capture/playback (docs/DIAGNOSTIC_REPLAY.md) against a
# synthetic deterministic machine, plus the bounded background writer.
add_executable(diagnostic_replay_tests
    tests/runtime/diagnostic_replay_test.cpp
    src/runtime/diagnostic_replay.cpp
    src/debug/replay_writer.cpp)
target_include_directories(diagnostic_replay_tests PRIVATE src/runtime src/debug)
find_package(Threads REQUIRED)
target_link_libraries(diagnostic_replay_tests PRIVATE Threads::Threads)
add_test(NAME diagnostic_replay_tests COMMAND diagnostic_replay_tests)
if(Python3_Interpreter_FOUND)
    add_test(NAME diagnostic_replay_args_test COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/runtime/diagnostic_replay_args_test.py")
endif()
# Host-stack budget guard — pure pthread/stack logic, links only
# src/runtime/mobile_platform.cpp.
add_executable(stack_guard_tests
    tests/runtime/stack_guard_test.cpp
    src/runtime/mobile_platform.cpp)
target_include_directories(stack_guard_tests PRIVATE src/runtime)
find_package(Threads REQUIRED)
target_link_libraries(stack_guard_tests PRIVATE Threads::Threads)
if(ANDROID)
    target_link_libraries(stack_guard_tests PRIVATE recomp::platform)
endif()
add_test(NAME stack_guard_tests COMMAND stack_guard_tests)

# FramePacer banked-frame throttling — wall-clock pacing, links only
# src/runtime/host_platform.cpp.
add_executable(pacer_tests
    tests/runtime/pacer_test.cpp
    src/runtime/host_platform.cpp)
target_include_directories(pacer_tests PRIVATE src/runtime)
if(WIN32)
    target_link_libraries(pacer_tests PRIVATE winmm)
endif()
add_test(NAME pacer_tests COMMAND pacer_tests)

# Self-heal proposal clustering — pure logic, links only the standalone
# clustering TU (no runtime/bus/overlay dependencies).
add_executable(selfheal_cluster_test
    tests/selfheal/cluster_test.cpp
    src/runtime/self_heal_cluster.cpp)
target_include_directories(selfheal_cluster_test PRIVATE src/runtime)
add_test(NAME selfheal_cluster_test COMMAND selfheal_cluster_test)

add_executable(selfheal_persistence_test tests/selfheal/persistence_test.cpp
    tools/bios_smoke/dispatch_stub.cpp)
target_include_directories(selfheal_persistence_test PRIVATE src/runtime)
target_link_gbarecomp_runtime_stack(selfheal_persistence_test)
add_test(NAME selfheal_persistence_test COMMAND selfheal_persistence_test)

add_executable(selfheal_overlay_symbols_test tests/selfheal/overlay_symbols_test.cpp)
target_include_directories(selfheal_overlay_symbols_test PRIVATE src/runtime src/armv4t)
add_test(NAME selfheal_overlay_symbols_test COMMAND selfheal_overlay_symbols_test)

add_executable(interpreter_smoke tests/armv4t/interpreter_smoke.cpp)
target_link_libraries(interpreter_smoke PRIVATE gbarecomp_armv4t)
add_test(NAME interpreter_smoke COMMAND interpreter_smoke)

add_executable(tail_dispatch_tests
    tests/armv4t/tail_dispatch_test.cpp
    tests/codegen/stubs.cpp
    src/gba/gba_waitstates.cpp)
target_include_directories(tail_dispatch_tests PRIVATE tests/codegen src/gba)
target_link_libraries(tail_dispatch_tests PRIVATE gbarecomp_armv4t)
add_test(NAME tail_dispatch_tests COMMAND tail_dispatch_tests)

add_executable(swi_snapshot_tests tests/armv4t/swi_snapshot_test.cpp
    tools/bios_smoke/dispatch_stub.cpp)
target_include_directories(swi_snapshot_tests PRIVATE src/armv4t src/debug src/gba)
target_link_gbarecomp_runtime_stack(swi_snapshot_tests)
add_test(NAME swi_snapshot_tests COMMAND swi_snapshot_tests)

add_executable(bios_irq_hle_tests tests/runtime/bios_irq_hle_test.cpp
    tools/bios_smoke/dispatch_stub.cpp)
target_include_directories(bios_irq_hle_tests PRIVATE src/armv4t src/gba src/runtime)
target_link_gbarecomp_runtime_stack(bios_irq_hle_tests)
add_test(NAME bios_irq_hle_tests COMMAND bios_irq_hle_tests)

add_executable(armv4t_tests tests/armv4t/test_main.cpp)
target_link_libraries(armv4t_tests PRIVATE gbarecomp_armv4t)
add_test(NAME armv4t_tests COMMAND armv4t_tests)

add_executable(thumb_tests tests/thumb/test_main.cpp)
target_link_libraries(thumb_tests PRIVATE gbarecomp_armv4t)
add_test(NAME thumb_tests COMMAND thumb_tests)

add_gbarecomp_runtime_stack_test(bus_tests tests/bus/test_main.cpp)
add_gbarecomp_runtime_stack_test(tcp_step_inst_tests tests/debug/tcp_step_inst_test.cpp)

add_executable(draw_memory_tests tests/ppu/draw_memory_test.cpp)
target_include_directories(draw_memory_tests PRIVATE src/gba)
add_test(NAME draw_memory_tests COMMAND draw_memory_tests)
if(GBARECOMP_NATIVE_DRAW_JOBS)
    add_gbarecomp_runtime_stack_test(draw_memory_bus_tests tests/ppu/draw_memory_bus_test.cpp)
endif()

# The SDK original-code differential gate takes an owner-provided cartridge;
# the test embeds no cartridge/BIOS data and skips when no input is supplied.
add_executable(mp2k_native_tests tests/gba/mp2k_native_test.cpp)
target_link_libraries(mp2k_native_tests PRIVATE gbarecomp_gba gbarecomp_armv4t)

# Independent original firmware oracle; the private BIOS is supplied locally,
# never embedded in the executable or repository. The fixture owns a minimal
# memory bridge so it tests the actual HLE service without scheduler timing.
add_executable(bios_fast_set_tests
    tests/runtime/bios_fast_set_test.cpp src/runtime/bios_hle.cpp)
target_include_directories(bios_fast_set_tests PRIVATE src/runtime src/armv4t src/gba)
target_sources(bios_fast_set_tests PRIVATE tests/runtime/bios_hle_test_stubs.cpp)
target_link_libraries(bios_fast_set_tests PRIVATE gbarecomp_armv4t)
set(GBARECOMP_BIOS_COPY_TEST_BIOS "" CACHE FILEPATH "Local canonical BIOS for native CpuFastSet contract")
if(GBARECOMP_BIOS_COPY_TEST_BIOS)
    add_test(NAME bios_fast_set_contract COMMAND bios_fast_set_tests "${GBARECOMP_BIOS_COPY_TEST_BIOS}")
else()
    add_test(NAME bios_fast_set_contract COMMAND bios_fast_set_tests)
endif()
set_tests_properties(bios_fast_set_contract PROPERTIES SKIP_RETURN_CODE 77)
add_executable(bios_math_tests
    tests/runtime/bios_math_test.cpp src/runtime/bios_hle.cpp)
target_include_directories(bios_math_tests PRIVATE src/runtime src/armv4t src/gba)
target_sources(bios_math_tests PRIVATE tests/runtime/bios_hle_test_stubs.cpp)
add_test(NAME bios_math_tests COMMAND bios_math_tests)
add_executable(bios_service_slices_tests
    tests/runtime/bios_service_slices_test.cpp src/runtime/bios_hle.cpp)
target_include_directories(bios_service_slices_tests PRIVATE src/runtime src/armv4t src/gba)
target_sources(bios_service_slices_tests PRIVATE tests/runtime/bios_hle_test_stubs.cpp)
add_test(NAME bios_service_slices_tests COMMAND bios_service_slices_tests)
add_executable(bios_native_math_tests
    tests/runtime/bios_native_math_test.cpp src/runtime/bios_hle.cpp)
target_include_directories(bios_native_math_tests PRIVATE src/runtime src/armv4t src/gba)
target_sources(bios_native_math_tests PRIVATE tests/runtime/bios_hle_test_stubs.cpp)
target_link_libraries(bios_native_math_tests PRIVATE gbarecomp_armv4t)
set(GBARECOMP_BIOS_MATH_TEST_BIOS "" CACHE FILEPATH "Local canonical BIOS for the BIOS HLE math contract")
if(GBARECOMP_BIOS_MATH_TEST_BIOS)
    add_test(NAME bios_native_math_contract COMMAND bios_native_math_tests "${GBARECOMP_BIOS_MATH_TEST_BIOS}")
else()
    add_test(NAME bios_native_math_contract COMMAND bios_native_math_tests)
endif()
set_tests_properties(bios_native_math_contract PROPERTIES SKIP_RETURN_CODE 77)
set(GBARECOMP_MP2K_TEST_ROM "" CACHE FILEPATH "Owner-provided MKSC USA ROM for native mixer contract checks")
if(GBARECOMP_MP2K_TEST_ROM)
    add_test(NAME mp2k_native_contract COMMAND mp2k_native_tests "${GBARECOMP_MP2K_TEST_ROM}")
else()
    add_test(NAME mp2k_native_contract COMMAND mp2k_native_tests)
endif()
set_tests_properties(mp2k_native_contract PROPERTIES SKIP_RETURN_CODE 77)

# Mixed local-CPU/RAM regions: authored instructions only, no ROM/BIOS input.
# Exercise exact prefix settlement as well as the complete admitted operation.
add_executable(gen_native_region_tests EXCLUDE_FROM_ALL tests/codegen/gen_native_region_tests.cpp)
target_link_libraries(gen_native_region_tests PRIVATE gbarecomp_recompile_core)
set(NATIVE_REGION_TEST_DIR "${CMAKE_CURRENT_BINARY_DIR}/native_region_tests_generated")
set(NATIVE_REGION_TEST_SOURCE "${NATIVE_REGION_TEST_DIR}/n02_generated.inc")
file(MAKE_DIRECTORY "${NATIVE_REGION_TEST_DIR}")
add_custom_command(OUTPUT "${NATIVE_REGION_TEST_SOURCE}"
    COMMAND gen_native_region_tests "${NATIVE_REGION_TEST_SOURCE}"
    DEPENDS gen_native_region_tests
    VERBATIM)
add_executable(native_region_tests
    tests/codegen/native_region_test.cpp "${NATIVE_REGION_TEST_SOURCE}")
target_include_directories(native_region_tests PRIVATE "${NATIVE_REGION_TEST_DIR}")
target_link_libraries(native_region_tests PRIVATE gbarecomp_armv4t)
add_test(NAME native_region_contract COMMAND native_region_tests)

add_gbarecomp_runtime_stack_test(bridge_iret_tests tests/runtime/bridge_iret_test.cpp)
add_gbarecomp_runtime_stack_test(irq_return_pending_tests tests/runtime/irq_return_pending_test.cpp)
if(GBARECOMP_NATIVE_REGIONS)
    add_gbarecomp_runtime_stack_test(native_region_admission_tests tests/runtime/native_region_admission_test.cpp)
    set_tests_properties(native_region_admission_tests PROPERTIES SKIP_RETURN_CODE 77)
    add_gbarecomp_runtime_stack_test(native_region_function_tests tests/runtime/native_region_function_test.cpp)
    target_sources(native_region_function_tests PRIVATE "${NATIVE_REGION_TEST_SOURCE}")
    target_include_directories(native_region_function_tests PRIVATE "${NATIVE_REGION_TEST_DIR}")
    set_tests_properties(native_region_function_tests PROPERTIES SKIP_RETURN_CODE 77)
endif()
add_gbarecomp_runtime_stack_test(high_resolution_tests tests/ppu/high_resolution_test.cpp)
add_gbarecomp_runtime_stack_test(native_ram_code_view_tests tests/runtime/native_ram_code_view_test.cpp)
add_executable(emit_ram_code_view_fixture EXCLUDE_FROM_ALL tests/codegen/emit_ram_code_view_fixture.cpp)
target_link_libraries(emit_ram_code_view_fixture PRIVATE gbarecomp_recompile_core)
set(RAM_CODE_VIEW_FIXTURE "${CMAKE_CURRENT_BINARY_DIR}/native_ram_code_view_fixture.cpp")
add_custom_command(OUTPUT "${RAM_CODE_VIEW_FIXTURE}"
    COMMAND $<TARGET_FILE:emit_ram_code_view_fixture> "${RAM_CODE_VIEW_FIXTURE}"
    DEPENDS emit_ram_code_view_fixture
    VERBATIM)
add_gbarecomp_runtime_stack_test(native_ram_code_view_function_tests "${RAM_CODE_VIEW_FIXTURE}")
set_tests_properties(native_ram_code_view_function_tests PROPERTIES SKIP_RETURN_CODE 77)
# The oracle's reference build configures -DGBARECOMP_SCANLINE_UNORDERED_REFERENCE=ON to
# compile the original unordered composition; no player build uses it.
if(GBARECOMP_SCANLINE_UNORDERED_REFERENCE)
    set_property(SOURCE src/gba/gba_ppu.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS GBARECOMP_SCANLINE_UNORDERED_REFERENCE=1)
endif()
# Deliberate separate-build oracle: stdout is a binary canonical-state corpus
# (about0.8GB), not routine CTest text. Build/run reference and candidate
# explicitly and compare the complete streams under a shared QA reservation.
add_executable(ordered_scanline_corpus EXCLUDE_FROM_ALL
    tests/ppu/ordered_scanline_corpus.cpp tools/bios_smoke/dispatch_stub.cpp)
target_include_directories(ordered_scanline_corpus PRIVATE src/gba src/debug src/armv4t src/runtime src/link)
target_link_gbarecomp_runtime_stack(ordered_scanline_corpus)

# Explicit full-byte expanded/provider corpus; it emits a large canonical
# stream for an independent original/candidate comparison, never default CTest.
add_executable(ordered_wide_scanline_corpus EXCLUDE_FROM_ALL
    tests/ppu/ordered_wide_scanline_corpus.cpp tools/bios_smoke/dispatch_stub.cpp)
target_include_directories(ordered_wide_scanline_corpus PRIVATE src/gba src/debug src/armv4t src/runtime src/link)
target_link_gbarecomp_runtime_stack(ordered_wide_scanline_corpus)
add_executable(high_resolution_jobs_tests tests/ppu/high_resolution_jobs_test.cpp src/gba/gba_high_resolution.cpp)
target_include_directories(high_resolution_jobs_tests PRIVATE src/gba)
add_test(NAME high_resolution_jobs_tests COMMAND high_resolution_jobs_tests)
add_executable(high_resolution_limits_tests tests/ppu/high_resolution_limits_test.cpp)
target_link_libraries(high_resolution_limits_tests PRIVATE gbarecomp_gba)
add_test(NAME high_resolution_limits_tests COMMAND high_resolution_limits_tests)

add_executable(high_resolution_gpu_tests EXCLUDE_FROM_ALL tests/ppu/high_resolution_gpu_test.cpp
    src/runtime/hd_gpu_renderer.cpp src/runtime/color_lut.cpp src/gba/gba_high_resolution.cpp)
target_include_directories(high_resolution_gpu_tests PRIVATE src/gba src/runtime)
target_compile_definitions(high_resolution_gpu_tests PRIVATE SDL_MAIN_HANDLED=1)
if(GBARECOMP_SDL2_OK)
    target_compile_definitions(high_resolution_gpu_tests PRIVATE GBARECOMP_HAVE_SDL2=1)
    target_include_directories(high_resolution_gpu_tests PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_libraries(high_resolution_gpu_tests PRIVATE ${SDL2_LIBRARIES})
endif()
# Hardware execution is deliberate and guarded, rather than an unattended
# default CTest launch which could interfere with another console's benchmark.
add_gbarecomp_runtime_stack_test(vertical_obj_tests tests/ppu/vertical_obj_test.cpp)
add_gbarecomp_runtime_stack_test(dma_tests tests/dma/test_main.cpp)
add_gbarecomp_runtime_stack_test(dma_bulk_tests tests/dma/bulk_test_main.cpp)
add_gbarecomp_runtime_stack_test(timer_tests tests/timers/test_main.cpp)
add_gbarecomp_runtime_stack_test(device_audio_window_tests tests/runtime/device_audio_window_test.cpp)
target_compile_definitions(device_audio_window_tests PRIVATE
    GBARECOMP_TEST_DEVICE_AUDIO_WINDOWS=1)

add_executable(gpio_tests tests/gpio/test_main.cpp)
target_link_libraries(gpio_tests PRIVATE gbarecomp_gba)
add_test(NAME gpio_tests COMMAND gpio_tests)

add_executable(rtc_tests tests/rtc/test_main.cpp)
target_link_libraries(rtc_tests PRIVATE gbarecomp_gba)
add_test(NAME rtc_tests COMMAND rtc_tests)

add_executable(irq_tests tests/irq/test_main.cpp)
target_link_libraries(irq_tests PRIVATE gbarecomp_gba)
add_test(NAME irq_tests COMMAND irq_tests)

add_executable(ppu_smoke_tests tests/ppu_smoke/test_main.cpp)
target_include_directories(ppu_smoke_tests PRIVATE src/runtime src/debug tests/ppu)
target_link_libraries(ppu_smoke_tests PRIVATE gbarecomp_runtime)
gbarecomp_target_link_host_stack(ppu_smoke_tests PRIVATE)
add_test(NAME ppu_smoke_tests COMMAND ppu_smoke_tests)
add_executable(ui_layer_tests tests/ppu/ui_layers_test.cpp)
target_include_directories(ui_layer_tests PRIVATE src/runtime src/debug)
target_link_libraries(ui_layer_tests PRIVATE gbarecomp_runtime)
gbarecomp_target_link_host_stack(ui_layer_tests PRIVATE)
add_test(NAME ui_layer_tests COMMAND ui_layer_tests)

add_executable(ppu_text_span_tests tests/ppu/text_span_contract.cpp)
target_link_libraries(ppu_text_span_tests PRIVATE gbarecomp_runtime)
gbarecomp_target_link_host_stack(ppu_text_span_tests PRIVATE)
add_test(NAME ppu_text_span_tests COMMAND ppu_text_span_tests)

add_executable(save_config_tests
    tests/runtime/save_config_test.cpp
    src/runtime/save_config.cpp)
target_include_directories(save_config_tests PRIVATE src/runtime)
target_link_libraries(save_config_tests PRIVATE gbarecomp_gba)
add_test(NAME save_config_tests COMMAND save_config_tests)

add_executable(launcher_input_cache_tests tests/runtime/launcher_input_cache_test.cpp)
target_include_directories(launcher_input_cache_tests PRIVATE src/runtime)
add_test(NAME launcher_input_cache_tests COMMAND launcher_input_cache_tests
    "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")

add_executable(presentation_layout_tests tests/presentation_layout/test_main.cpp)
target_include_directories(presentation_layout_tests PRIVATE src/runtime)
add_test(NAME presentation_layout_tests COMMAND presentation_layout_tests)

add_executable(simulation_archive_tests tests/simulation_archive/test_main.cpp)
target_include_directories(simulation_archive_tests PRIVATE src/gba)
add_test(NAME simulation_archive_tests COMMAND simulation_archive_tests)

add_executable(host_capture_tests tests/host_capture_test.cpp
    src/runtime/host_capture.cpp)
target_include_directories(host_capture_tests PRIVATE src/runtime)
add_test(NAME host_capture_unbounded_audio COMMAND host_capture_tests
    "${CMAKE_CURRENT_BINARY_DIR}/host_capture_unbounded.wav")
add_test(NAME host_capture_bounded_audio COMMAND host_capture_tests
    "${CMAKE_CURRENT_BINARY_DIR}/host_capture_bounded.wav" 1)
add_test(NAME host_capture_invalid_audio COMMAND host_capture_tests
    "${CMAKE_CURRENT_BINARY_DIR}/absent-capture-output/host_capture.wav" invalid)

# Touch input: gesture recognizer, hub rings/scripts, key synthesis, JSON.
add_gbarecomp_runtime_stack_test(touch_input_tests tests/touch_input/test_main.cpp)
add_gbarecomp_runtime_stack_test(multiplayer_session_tests tests/link/session_test.cpp)
add_gbarecomp_runtime_stack_test(native_bios_wait_tests tests/link/native_bios_wait_test.cpp)
if(NOT GBARECOMP_EMBEDDED)
    target_sources(native_bios_wait_tests PRIVATE src/runtime/joyboot.cpp)
endif()
target_include_directories(native_bios_wait_tests PRIVATE src/runtime)
add_gbarecomp_runtime_stack_test(multiplayer_device_interval_tests tests/link/device_interval_test.cpp)
add_gbarecomp_runtime_stack_test(wireless_tests tests/link/wireless_test.cpp)
add_subdirectory(tests/link)
add_subdirectory(tests/timing)
include(cmake/GbaNetplay.cmake)

option(GBARECOMP_BUILD_PERFORMANCE_TOOLS "Build explicit host-cost qualification tools" OFF)
if(GBARECOMP_BUILD_PERFORMANCE_TOOLS)
    add_executable(gba_session_benchmark tools/performance/session_benchmark.cpp
        tools/bios_smoke/dispatch_stub.cpp)
    target_link_gbarecomp_runtime_stack(gba_session_benchmark)
    if(GBARECOMP_NETPLAY)
        target_compile_definitions(gba_session_benchmark PRIVATE GBARECOMP_CHECKPOINT_BENCHMARK=1)
        target_link_libraries(gba_session_benchmark PRIVATE gbarecomp_netplay)
    endif()
    add_executable(gba_audio_capture_qualification tools/performance/audio_capture_qualification.cpp)
    target_include_directories(gba_audio_capture_qualification PRIVATE src/debug)
    target_link_libraries(gba_audio_capture_qualification PRIVATE gbarecomp_gba)
    add_test(NAME audio_capture_qualification COMMAND gba_audio_capture_qualification)
endif()

# P6 differential-gate primitives (offline; full-RAM snapshot/restore/diff).
add_executable(heal_gate_tests
    tests/heal_gate/heal_gate_test.cpp
    tests/heal_gate/runtime_stubs.cpp)
target_link_libraries(heal_gate_tests PRIVATE gbarecomp_heal_gate)
add_test(NAME heal_gate_tests COMMAND heal_gate_tests)

# ─────────────────────────────────────────────────────────────────────
# codegen_tests — L1 per-IrOp diff harness.
#
# Architecture:
#   1. tests/codegen/test_cases.cpp lists per-IrOp test cases.
#   2. gen_codegen_tests.exe reads that list, invokes the same
#      ArmCodegen used by tools/gba_recompile, and emits one C
#      function per case into ${CMAKE_BINARY_DIR}/codegen_tests_generated/
#      test_funcs.cpp.
#   3. codegen_tests.exe links test_main.cpp + test_cases.cpp +
#      stubs.cpp + the generated test_funcs.cpp against
#      gbarecomp_armv4t. It runs both the interpreter and the
#      generated function per case and diffs the resulting state.
#
# Per PRINCIPLES.md "Interpreter is informative, never load-bearing":
# the interpreter is the diff-oracle, never a runtime fallback. Any
# divergence is a real codegen bug to fix in arm_codegen.cpp.
# ─────────────────────────────────────────────────────────────────────
add_executable(gen_codegen_tests
    tests/codegen/gen_codegen_tests.cpp
    tests/codegen/test_cases.cpp
)
target_include_directories(gen_codegen_tests PRIVATE
    tests/codegen
    src/armv4t)
target_link_libraries(gen_codegen_tests PRIVATE gbarecomp_recompile_core)

# NOTE: must not collide with the codegen_tests TARGET name. On Windows the
# executable gains a .exe suffix so a same-named directory is harmless, but on
# macOS/Linux the linker output path and this directory are the same string and
# the link fails with "Is a directory" (errno 21).
set(CODEGEN_TESTS_OUTDIR
    ${CMAKE_CURRENT_BINARY_DIR}/codegen_tests_generated)
set(CODEGEN_TESTS_GENFILE
    ${CODEGEN_TESTS_OUTDIR}/test_funcs.cpp)

file(MAKE_DIRECTORY ${CODEGEN_TESTS_OUTDIR})

add_custom_command(
    OUTPUT  ${CODEGEN_TESTS_GENFILE}
    COMMAND gen_codegen_tests ${CODEGEN_TESTS_GENFILE}
    DEPENDS gen_codegen_tests
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/codegen/test_cases.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/codegen/test_cases.h
    COMMENT "Emitting L1 codegen test functions"
    VERBATIM
)

add_executable(codegen_tests
    tests/codegen/test_main.cpp
    tests/codegen/test_cases.cpp
    tests/codegen/overlay_runtime_compile_smoke.cpp
    tests/codegen/stubs.cpp
    src/gba/gba_waitstates.cpp
    ${CODEGEN_TESTS_GENFILE}
)
target_include_directories(codegen_tests PRIVATE
    tests/codegen
    src/runtime
    src/armv4t
    src/gba)
target_link_libraries(codegen_tests PRIVATE gbarecomp_armv4t)
add_test(NAME codegen_tests COMMAND codegen_tests)

# ─────────────────────────────────────────────────────────────────────────────
# selfheal_stage2_bios_identical — Stage-2 GFP1 byte-identity gate. Proves a
# healed-to-native BIOS function (0xBA4 exclude fixture) executes instruction-
# for-instruction identically to the fully-static corpus (static == bridge ==
# heal_cold == heal_warm). Heavy + needs the gitignored ROM/BIOS + a built
# MinishCapRecomp, so it is OPT-IN: pass -DGBARECOMP_SELFHEAL_MC_DIR=<MC dir>.
# Skips (ctest "Skipped") if the assets are absent.
# ─────────────────────────────────────────────────────────────────────────────
if(GBARECOMP_SELFHEAL_MC_DIR)
    find_program(BASH_EXE bash HINTS C:/msys64/usr/bin /usr/bin)
    if(BASH_EXE)
        add_test(NAME selfheal_stage2_bios_identical
            COMMAND ${BASH_EXE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/selfheal/stage2_bios_identical.sh)
        set_tests_properties(selfheal_stage2_bios_identical PROPERTIES
            ENVIRONMENT "GBARECOMP_ROOT=${CMAKE_CURRENT_SOURCE_DIR};MC_DIR=${GBARECOMP_SELFHEAL_MC_DIR}"
            SKIP_RETURN_CODE 77
            TIMEOUT 2400)
        # selfheal_coverage_sweep — drives the built MC from every savestate with
        # the self-heal recompiler on and asserts FULLY_STATIC for each scene
        # (the doctrine's "done"). Surfaces remaining finder gaps; doubles as a
        # coverage regression guard. Same opt-in / SKIP-77 contract.
        add_test(NAME selfheal_coverage_sweep
            COMMAND ${BASH_EXE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/selfheal/coverage_sweep.sh)
        set_tests_properties(selfheal_coverage_sweep PROPERTIES
            ENVIRONMENT "GBARECOMP_ROOT=${CMAKE_CURRENT_SOURCE_DIR};MC_DIR=${GBARECOMP_SELFHEAL_MC_DIR}"
            SKIP_RETURN_CODE 77
            TIMEOUT 2400)
    else()
        message(STATUS "gbarecomp: bash not found; skipping "
                       "selfheal_stage2_bios_identical + selfheal_coverage_sweep")
    endif()
endif()

# ─────────────────────────────────────────────────────────────────────────────
# Oracle binary — opt-in (-DGBARECOMP_BUILD_ORACLE=ON). Embeds libmgba
# (MPL-2.0). Per PRINCIPLES.md the native build has zero copyleft deps;
# the oracle binary is the ONLY place libmgba may be linked, and it
# runs as a SEPARATE PROCESS over TCP.
# ─────────────────────────────────────────────────────────────────────────────
option(GBARECOMP_BUILD_ORACLE
       "Build the mGBA-backed oracle (requires third_party/mgba/build/libmgba.a)"
       OFF)
if(GBARECOMP_BUILD_ORACLE)
    add_subdirectory(oracle)
endif()

# ─────────────────────────────────────────────────────────────────────────────
# runtime.cmake — game projects (e.g. MinishCapRecomp) include this to add
# a runnable target that links generated C against the runtime libs.
# ─────────────────────────────────────────────────────────────────────────────
configure_file(
    cmake/runtime.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/runtime.cmake
    @ONLY
)

if(GBARECOMP_SDL2_OK AND EXISTS "${GBARECOMP_RUNTIME_UI_ROOT}/src/recomp_runtime_ui.h")
    add_executable(gba_touch_controls_contract_tests
        tests/host_input/touch_controls_contract.cpp
        tools/bios_smoke/dispatch_stub.cpp)
    target_link_gbarecomp_runtime_stack(gba_touch_controls_contract_tests)
    recomp_target_launcher_ui(gba_touch_controls_contract_tests CONSOLE gba)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_definitions(gba_touch_controls_contract_tests PRIVATE GBARECOMP_TOUCH_CAPTURE=1)
        target_link_options(gba_touch_controls_contract_tests PRIVATE "-Wl,--wrap=SDL_RenderPresent")
    endif()
    add_test(NAME gba_touch_controls_contract COMMAND gba_touch_controls_contract_tests
        "${CMAKE_CURRENT_BINARY_DIR}/touch-controls-contract-fixture")
    set_tests_properties(gba_touch_controls_contract PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(GBARECOMP_SDL2_OK AND EXISTS "${GBARECOMP_RUNTIME_UI_ROOT}/src/consoles/gba/gba_pad_binds.h")
    add_executable(gba_controller_menu_contract_tests tests/host_input/controller_menu_contract.cpp
        tools/bios_smoke/dispatch_stub.cpp)
    target_link_gbarecomp_runtime_stack(gba_controller_menu_contract_tests)
    recomp_target_launcher_ui(gba_controller_menu_contract_tests CONSOLE gba)
    # The launcher seam includes the native frame API, which requires C++20.
    target_compile_features(gba_controller_menu_contract_tests PRIVATE cxx_std_20)
    add_test(NAME gba_controller_menu_contract COMMAND gba_controller_menu_contract_tests
        "${CMAKE_CURRENT_BINARY_DIR}/controller-contract-fixture")
    set_tests_properties(gba_controller_menu_contract PROPERTIES SKIP_RETURN_CODE 77)
    file(STRINGS "${GBARECOMP_RUNTIME_UI_ROOT}/src/common/pad_binds.h" _rui_wheel_binds REGEX "RUI_PAD_BINDS_HAS_WHEEL")
    if(_rui_wheel_binds)
        add_executable(gba_racing_wheel_contract_tests tests/host_input/racing_wheel_contract.cpp
            tools/bios_smoke/dispatch_stub.cpp)
        target_link_gbarecomp_runtime_stack(gba_racing_wheel_contract_tests)
        recomp_target_launcher_ui(gba_racing_wheel_contract_tests CONSOLE gba)
        target_compile_features(gba_racing_wheel_contract_tests PRIVATE cxx_std_20)
        add_test(NAME gba_racing_wheel_contract COMMAND gba_racing_wheel_contract_tests
            "${CMAKE_CURRENT_BINARY_DIR}/racing-wheel-fixture")
        set_tests_properties(gba_racing_wheel_contract PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT APPLE)
        if(GBARECOMP_ENABLE_MODS)
            add_executable(mod_native_save_path_tests tests/mod_runtime/native_save_path_test.cpp
                tools/bios_smoke/dispatch_stub.cpp)
            target_link_gbarecomp_runtime_stack(mod_native_save_path_tests)
            recomp_target_launcher_ui(mod_native_save_path_tests CONSOLE gba)
            add_test(NAME mod_native_save_path COMMAND mod_native_save_path_tests
                "${CMAKE_CURRENT_BINARY_DIR}/native-save-path-fixture")
        endif()
        add_executable(gba_display_contract_tests tests/host_input/display_contract.cpp
            tools/bios_smoke/dispatch_stub.cpp)
        target_link_gbarecomp_runtime_stack(gba_display_contract_tests)
        recomp_target_launcher_ui(gba_display_contract_tests CONSOLE gba)
        target_link_options(gba_display_contract_tests PRIVATE "-Wl,--wrap=SDL_RenderPresent")
        add_test(NAME gba_display_contract COMMAND gba_display_contract_tests
            "${CMAKE_CURRENT_BINARY_DIR}/display-contract-fixture")
    endif()
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/pixel_filters.cmake")

target_link_libraries(diagnostic_replay_tests PRIVATE recomp_diagnostics_core)
foreach(mod_test IN ITEMS codebreaker_memory_tests cartridge_mod_state_tests mod_rom_data_tests mod_runtime_tests mod_resource_ui_tests mod_diagnostics_ui_tests)
    if(TARGET ${mod_test})
        target_link_libraries(${mod_test} PRIVATE recomp_mod_core)
    endif()
endforeach()
foreach(platform_test IN ITEMS boot_asset_tests rom_input_tests mod_runtime_tests
        mod_resource_ui_tests mod_diagnostics_ui_tests pacer_tests)
    if(TARGET ${platform_test})
        target_link_libraries(${platform_test} PRIVATE retro_presentation)
    endif()
endforeach()
foreach(audio_test IN ITEMS audio_drc_tests audio_drc_window_corpus web_audio_dsp_tests)
    if(TARGET ${audio_test})
        target_link_libraries(${audio_test} PRIVATE gbarecomp_shared_audio_headers)
    endif()
endforeach()

if(GBARECOMP_SDL2_OK AND NOT EMSCRIPTEN)
    target_sources(gbarecomp_runtime PRIVATE "${RECOMP_SHARED_CORE_ROOT}/recomp-presentation-core/src/sdl2.c")
endif()
target_link_libraries(presentation_layout_tests PRIVATE retro_presentation)
target_link_libraries(ppu_smoke_tests PRIVATE retro_presentation)
