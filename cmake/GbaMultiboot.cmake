# SPDX-License-Identifier: MIT
# Developer build only. Link the generated objects into the host, never the
# inputs or the recompiler. The original image is supplied at run time.
function(gbarecomp_add_multiboot target directory)
    set(program "${directory}/program.bin")
    set(seeds "${directory}/entries.tsv")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/${target}-native")
    set(sources "${output}/dispatch_table.cpp" "${output}/symbol_map.cpp")
    foreach(i RANGE 0 31)
        if(i LESS 10)
            set(i "0${i}")
        endif()
        list(APPEND sources "${output}/recompiled_0${i}.cpp")
    endforeach()
    add_custom_command(OUTPUT ${sources} "${output}/recompiled.h"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${output}"
        COMMAND gba_recompile --rom "${program}" --rom-base 0x02000000
            --entry 0x02000000 --symbols "${seeds}" --codegen-shards 32 --out "${output}"
        DEPENDS gba_recompile "${program}" "${seeds}" VERBATIM)
    add_library(${target} OBJECT ${sources})
    target_link_libraries(${target} PUBLIC gbarecomp::embedded)
    set_property(TARGET ${target} PROPERTY POSITION_INDEPENDENT_CODE ON)
    target_compile_features(${target} PUBLIC cxx_std_20)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable)
    endif()
endfunction()
