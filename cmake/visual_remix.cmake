# Optional Visual Remix presentation adapter (recomp-remix-api).
#
# Off by default. A build without this option contains none of the adapter,
# needs no extra submodule and behaves exactly as before. With it, the adapter
# stays inert until the player enables a data-only .gbamod package that names
# the trusted plugin "gbarecomp.visual_remix". See docs/VISUAL_REMIX.md.
option(GBARECOMP_ENABLE_VISUAL_REMIX
    "Build the optional Visual Remix presentation adapter (needs GBARECOMP_ENABLE_MODS)" OFF)
set(RECOMP_REMIX_CORE_DIR "" CACHE PATH
    "Optional path to a private recomp-remix-core checkout (empty links the public stub)")
option(GBARECOMP_REMIX_USE_SAMPLE_CORE
    "Link the small public recomp-remix-api sample core instead of the stub (public tests only)" OFF)
if(NOT GBARECOMP_ENABLE_VISUAL_REMIX)
    return()
endif()
if(NOT GBARECOMP_ENABLE_MODS)
    message(FATAL_ERROR
        "GBARECOMP_ENABLE_VISUAL_REMIX requires GBARECOMP_ENABLE_MODS=ON: "
        "a remix is activated only by an enabled mod package.")
endif()

set(_remix_root "${CMAKE_CURRENT_LIST_DIR}/..")
set(_remix_api "${_remix_root}/external/shared-cores/recomp-remix-api")
if(NOT TARGET recomp-remix-api::headers)
    if(NOT EXISTS "${_remix_api}/CMakeLists.txt")
        message(FATAL_ERROR
            "Missing recomp-remix-api submodule at '${_remix_api}'. Run "
            "`git submodule update --init external/shared-cores/recomp-remix-api` and re-configure.")
    endif()
    # The API project's own tests stay out of this build; the sample core is
    # only compiled when a test below links it.
    set(_remix_had_testing FALSE)
    if(DEFINED BUILD_TESTING)
        set(_remix_had_testing TRUE)
        set(_remix_saved_testing "${BUILD_TESTING}")
    endif()
    set(BUILD_TESTING OFF)
    set(RECOMP_REMIX_API_BUILD_SAMPLE ON CACHE BOOL "" FORCE)
    add_subdirectory("${_remix_api}" "${CMAKE_BINARY_DIR}/shared-recomp-remix-api" EXCLUDE_FROM_ALL)
    if(_remix_had_testing)
        set(BUILD_TESTING "${_remix_saved_testing}")
    else()
        unset(BUILD_TESTING)
    endif()
endif()

if(NOT TARGET gbarecomp_remix_impl)
    add_library(gbarecomp_remix_impl INTERFACE)
    if(RECOMP_REMIX_CORE_DIR)
        if(NOT EXISTS "${RECOMP_REMIX_CORE_DIR}/CMakeLists.txt")
            message(FATAL_ERROR
                "RECOMP_REMIX_CORE_DIR='${RECOMP_REMIX_CORE_DIR}' does not contain CMakeLists.txt")
        endif()
        if(NOT TARGET recomp-remix-core::core)
            set(RECOMP_REMIX_BUILD_PURPOSE "player" CACHE STRING "Build purpose" FORCE)
            set(RECOMP_REMIX_ENABLE_DEV_TOOLS OFF CACHE BOOL "" FORCE)
            add_subdirectory("${RECOMP_REMIX_CORE_DIR}"
                "${CMAKE_BINARY_DIR}/private-recomp-remix-core" EXCLUDE_FROM_ALL)
        endif()
        target_link_libraries(gbarecomp_remix_impl INTERFACE recomp-remix-core::core)
        message(STATUS "gbarecomp: Visual Remix linked: recomp-remix-core (${RECOMP_REMIX_CORE_DIR})")
    elseif(GBARECOMP_REMIX_USE_SAMPLE_CORE)
        target_link_libraries(gbarecomp_remix_impl INTERFACE recomp-remix-api::sample_core)
        message(STATUS "gbarecomp: Visual Remix linked: recomp-remix-api::sample_core")
    else()
        target_link_libraries(gbarecomp_remix_impl INTERFACE recomp-remix-api::stub)
        message(STATUS "gbarecomp: Visual Remix linked: recomp-remix-api::stub")
    endif()
endif()

# The present-time hook lives in the SDL host window. Without a window the
# option is accepted and stays inert, like the pixel filters.
if(GBARECOMP_SDL2_OK)
    target_sources(gbarecomp_runtime PRIVATE "${_remix_root}/src/runtime/gba_remix.cpp")
    target_compile_definitions(gbarecomp_runtime PRIVATE GBARECOMP_ENABLE_VISUAL_REMIX=1)
    # Read by gbarecomp_add_game: the launcher seam prints the build version.
    set_property(GLOBAL PROPERTY GBARECOMP_VISUAL_REMIX_LINKED TRUE)
    target_link_libraries(gbarecomp_runtime PUBLIC gbarecomp_remix_impl)
endif()

if(ANDROID OR EMSCRIPTEN OR GBARECOMP_EMBEDDED)
    return()
endif()

# Adapter tests. Each compiles the adapter itself against one core.
function(_gbarecomp_remix_test target source core)
    add_executable(${target} "${_remix_root}/tests/visual_remix/${source}"
        "${_remix_root}/src/runtime/gba_remix.cpp" ${ARGN})
    target_include_directories(${target} PRIVATE "${_remix_root}/src/runtime")
    target_compile_definitions(${target} PRIVATE GBARECOMP_ENABLE_VISUAL_REMIX=1
        "RRMX_TEST_EXAMPLES_DIR=\"${_remix_api}/examples\"")
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_link_libraries(${target} PRIVATE gbarecomp_gba ${core})
endfunction()

# The capture test brings its own recording core.
_gbarecomp_remix_test(visual_remix_capture_tests remix_capture_test.cpp recomp-remix-api::headers)
add_test(NAME visual_remix_capture COMMAND visual_remix_capture_tests)

_gbarecomp_remix_test(visual_remix_stub_tests remix_adapter_test.cpp recomp-remix-api::stub)
target_compile_definitions(visual_remix_stub_tests PRIVATE RRMX_TEST_CORE=0
    "RRMX_TEST_CORE_NAME=\"stub\"")
add_test(NAME visual_remix_stub COMMAND visual_remix_stub_tests)

# End to end through the real mod runtime: package on disk, enable, commit.
_gbarecomp_remix_test(visual_remix_sample_tests remix_adapter_test.cpp recomp-remix-api::sample_core
    "${_remix_root}/src/runtime/mod_runtime.cpp"
    "${_remix_root}/src/runtime/codebreaker.cpp"
    "${_remix_root}/src/runtime/mod_function_hooks.cpp"
    "${_remix_root}/src/runtime/asset_picker.cpp"
    "${_remix_root}/src/runtime/host_platform.cpp")
target_include_directories(visual_remix_sample_tests PRIVATE
    "${_remix_root}/src/gba" "${_remix_root}/src/armv4t")
target_compile_definitions(visual_remix_sample_tests PRIVATE RRMX_TEST_CORE=1
    "RRMX_TEST_CORE_NAME=\"sample\""
    GBARECOMP_ENABLE_MODS=1)
target_link_libraries(visual_remix_sample_tests PRIVATE
    gbarecomp_rom_input recomp_mod_core retro_presentation)
if(WIN32 OR MSYS)
    target_link_libraries(visual_remix_sample_tests PRIVATE comdlg32 user32 winmm)
endif()
add_test(NAME visual_remix_sample COMMAND visual_remix_sample_tests)

if(RECOMP_REMIX_CORE_DIR)
    _gbarecomp_remix_test(visual_remix_core_tests remix_adapter_test.cpp recomp-remix-core::core)
    target_compile_definitions(visual_remix_core_tests PRIVATE RRMX_TEST_CORE=2
    "RRMX_TEST_CORE_NAME=\"core\"")
    add_test(NAME visual_remix_core COMMAND visual_remix_core_tests)
endif()
