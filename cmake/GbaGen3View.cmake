# Read-only presentation mechanism; ROM layouts and package identities are title data.
include_guard(GLOBAL)
function(gbarecomp_target_gen3_view target)
    cmake_parse_arguments(VIEW "" "PROFILE" "" ${ARGN})
    if(VIEW_UNPARSED_ARGUMENTS OR NOT VIEW_PROFILE)
        message(FATAL_ERROR "gbarecomp_target_gen3_view requires title-owned PROFILE source")
    endif()
    set(_dir "${GBARECOMP_ROOT}/src/presentation/gen3")
    target_sources(${target} PRIVATE
        "${_dir}/field_view.cpp" "${_dir}/object_view.cpp" "${_dir}/ui_view.cpp"
        "${_dir}/adaptive_view_plugin.cpp" "${VIEW_PROFILE}")
    target_include_directories(${target} PRIVATE "${_dir}")
    target_compile_definitions(${target} PRIVATE
        "$<$<NOT:$<STREQUAL:${GBARECOMP_EXECUTION_PROFILE},lle>>:GBARECOMP_GEN3_UI_HLE=1>")
    if(BUILD_TESTING AND NOT ANDROID)
        add_executable(${target}_view_tests "${GBARECOMP_ROOT}/tests/gen3_view/test_main.cpp"
            "${_dir}/field_view.cpp" "${_dir}/object_view.cpp" "${_dir}/ui_view.cpp" "${VIEW_PROFILE}")
        target_include_directories(${target}_view_tests PRIVATE "${_dir}" "${GBARECOMP_ROOT}/src/gba")
        target_compile_definitions(${target}_view_tests PRIVATE "$<TARGET_PROPERTY:${target},COMPILE_DEFINITIONS>")
        target_link_libraries(${target}_view_tests PRIVATE gbarecomp_gba)
        add_test(NAME ${target}_view_tests COMMAND ${target}_view_tests)
    endif()
endfunction()
