# Shared native root for gbarecomp Android games (driven by Gradle's
# externalNativeBuild, see gbarecomp-app.gradle). Builds SDL2 as a shared
# library, then the game's own CMake project, whose Android target must be
# named `main` (libmain.so is what SDLActivity loads).
cmake_minimum_required(VERSION 3.24)
project(GbarecompAndroidApp C CXX)

if(NOT GBA_GAME_ROOT OR NOT EXISTS "${GBA_GAME_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR "GBA_GAME_ROOT must name the game repository root")
endif()

set(GBARECOMP_ANDROID_SDL_ROOT "${CMAKE_CURRENT_LIST_DIR}/../third_party/SDL")
if(NOT EXISTS "${GBARECOMP_ANDROID_SDL_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR
        "SDL submodule missing: git submodule update --init platform/android/third_party/SDL")
endif()

set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${GBARECOMP_ANDROID_SDL_ROOT}" sdl_build)

add_subdirectory("${GBA_GAME_ROOT}" game_build)

if(NOT TARGET main)
    message(FATAL_ERROR "The game project must define an Android target named 'main'")
endif()

# The top-level binary directory is this ABI's actual externalNativeBuild
# cache. Gradle requests this target for release variants; its dependency on
# main also protects direct release-profile native builds before linking.
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
add_custom_target(gbarecomp_release_guard
    COMMAND "${Python3_EXECUTABLE}" "${GBARECOMP_ROOT}/tools/require_release.py"
        --build-dir "${CMAKE_BINARY_DIR}"
    COMMENT "Checking Android native player release profile"
    VERBATIM)
if(GBARECOMP_ANDROID_PACKAGE_RELEASE OR GBARECOMP_BUILD_PROFILE STREQUAL release)
    add_dependencies(main gbarecomp_release_guard)
endif()
