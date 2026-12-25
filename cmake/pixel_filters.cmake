# Optional pixel-art filters over the finished picture: xBR and ScaleFX are
# compiled into the runtime; HQx stays a separate replaceable library.
option(GBARECOMP_ENABLE_PIXEL_FILTERS "Build the optional xBR and ScaleFX presentation filters" OFF)
include("${CMAKE_CURRENT_LIST_DIR}/hq2x.cmake")
if((GBARECOMP_ENABLE_PIXEL_FILTERS OR GBARECOMP_ENABLE_HQ2X) AND GBARECOMP_SDL2_OK)
    set(_filter_root "${CMAKE_CURRENT_LIST_DIR}/..")
    set(GBARECOMP_PIXEL_FILTER_SOURCES
        "${_filter_root}/src/runtime/pixel_filter.cpp"
        "${_filter_root}/third_party/xbr/xbr.cpp"
        "${_filter_root}/third_party/scalefx/scalefx.cpp")
    set(GBARECOMP_PIXEL_FILTER_INCLUDES "${_filter_root}/src/runtime"
        "${_filter_root}/third_party/xbr" "${_filter_root}/third_party/scalefx")
    target_sources(gbarecomp_runtime PRIVATE ${GBARECOMP_PIXEL_FILTER_SOURCES})
    target_include_directories(gbarecomp_runtime PRIVATE ${GBARECOMP_PIXEL_FILTER_INCLUDES})
    target_compile_definitions(gbarecomp_runtime PRIVATE GBARECOMP_ENABLE_PIXEL_FILTERS=1)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        # Fused multiply-add would decide ScaleFX ties differently per CPU.
        set_source_files_properties("${_filter_root}/third_party/scalefx/scalefx.cpp"
            PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
    endif()

    if(NOT ANDROID)
        add_executable(pixel_filter_tests tests/pixel_filter/pixel_filter_test.cpp ${GBARECOMP_PIXEL_FILTER_SOURCES})
        target_include_directories(pixel_filter_tests PRIVATE ${GBARECOMP_PIXEL_FILTER_INCLUDES})
        target_compile_features(pixel_filter_tests PRIVATE cxx_std_20)
        add_test(NAME pixel_filter COMMAND pixel_filter_tests
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/pixel_filter/reference")
        # Reruns the pinned upstream shaders through OpenGL to rewrite the
        # committed reference pictures. Not part of a normal build.
        find_package(OpenGL QUIET)
        if(OPENGL_FOUND)
            add_executable(pixel_filter_reference EXCLUDE_FROM_ALL tests/pixel_filter/make_reference.cpp)
            target_include_directories(pixel_filter_reference PRIVATE ${SDL2_INCLUDE_DIRS})
            target_link_libraries(pixel_filter_reference PRIVATE ${SDL2_LIBRARIES} ${OPENGL_LIBRARIES})
            target_compile_definitions(pixel_filter_reference PRIVATE SDL_MAIN_HANDLED)
            target_compile_features(pixel_filter_reference PRIVATE cxx_std_20)
        endif()
    endif()
endif()

# Adds the shared "Pixel Smoothing" plugin to a title. The title owns the mod
# package that names these ids and lists the filter choices.
function(gbarecomp_target_pixel_smoothing target)
    cmake_parse_arguments(SMOOTHING "" "PACKAGE;FEATURE;PLUGIN" "" ${ARGN})
    if(SMOOTHING_UNPARSED_ARGUMENTS OR NOT SMOOTHING_PACKAGE OR NOT SMOOTHING_FEATURE OR NOT SMOOTHING_PLUGIN)
        message(FATAL_ERROR "gbarecomp_target_pixel_smoothing requires PACKAGE, FEATURE and PLUGIN")
    endif()
    if(NOT GBARECOMP_ENABLE_PIXEL_FILTERS AND NOT GBARECOMP_ENABLE_HQ2X)
        message(FATAL_ERROR "Set GBARECOMP_ENABLE_PIXEL_FILTERS before gbarecomp_add_game")
    endif()
    gbarecomp_stage_hq2x(${target})
    # Without SDL there is no window and no filter; the choice stays inert.
    get_target_property(_sources gbarecomp_runtime SOURCES)
    if(NOT _sources MATCHES "pixel_filter")
        return()
    endif()
    set(_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/..")
    target_sources(${target} PRIVATE "${_root}/src/runtime/pixel_filter_plugin.cpp")
    target_include_directories(${target} PRIVATE "${_root}/src/runtime")
    target_compile_definitions(${target} PRIVATE
        "GBARECOMP_SMOOTHING_PACKAGE=\"${SMOOTHING_PACKAGE}\""
        "GBARECOMP_SMOOTHING_FEATURE=\"${SMOOTHING_FEATURE}\""
        "GBARECOMP_SMOOTHING_PLUGIN=\"${SMOOTHING_PLUGIN}\"")
endfunction()
