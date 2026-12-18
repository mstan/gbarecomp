# SPDX-License-Identifier: MIT
# Developer build only. Link the generated objects into the host, never the
# inputs or the recompiler. The original image is supplied at run time.
function(gbarecomp_add_multiboot target directory)
    set(program "${directory}/program.bin")
    set(seeds "${directory}/entries.tsv")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/${target}-native")
    set(prefix "")
    if(ARGV2 STREQUAL "alternate")
        set(prefix alt_)
        set(program "${directory}/alternate.bin")
        set(seeds "${directory}/alternate.tsv")
        set(options --output-prefix alt_)
    endif()
    set(sources "${output}/${prefix}dispatch_table.cpp" "${output}/${prefix}symbol_map.cpp")
    foreach(i RANGE 0 31)
        if(i LESS 10)
            set(i "0${i}")
        endif()
        list(APPEND sources "${output}/${prefix}recompiled_0${i}.cpp")
    endforeach()
    set(base 0x02000000)
    if(GBARECOMP_LINK_CARTRIDGE AND NOT GBARECOMP_LINK_CARTRIDGE STREQUAL "gcmb")
        set(base 0x08000000)
        set(config "${directory}/cartridge.toml")
        # The default discovery budget is exhausted by the cartridge's
        # required callbacks before copied ARM modules enter the worklist.
        set(options --config "${config}" --max-functions 32768)
    endif()
    add_custom_command(OUTPUT ${sources} "${output}/${prefix}recompiled.h"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${output}"
        COMMAND gba_recompile --rom "${program}" --rom-base ${base}
            --entry ${base} ${options} --symbols "${seeds}" --codegen-shards 32 --out "${output}"
        DEPENDS gba_recompile "${program}" "${seeds}" ${config} VERBATIM)
    add_library(${target} OBJECT ${sources})
    target_link_libraries(${target} PUBLIC gbarecomp::embedded)
    set_property(TARGET ${target} PROPERTY POSITION_INDEPENDENT_CODE ON)
    target_compile_features(${target} PUBLIC cxx_std_20)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable)
    endif()
endfunction()
