# ps2x_add_vu_translation(<runner target> ELF <file> VU1_IMAGES <file> VU0_IMAGES <file>)
#
# Translates the images of a game's two images files from its ELF into <build>/generated-vu1 (never the source tree:
# the sources quote the game's microcode), compiles them /fp:precise as vu1n_programs (the fast arithmetic of
# runtime/vu1n.h) and vu1n_programs_ref (the reference one, VU1N_MATH_REFERENCE), and links vu1n_programs, the runtime
# and the glue (ps2xInstallVuTranslation) into the runner. The generated code stays in its own library: no unity
# build, no precompiled header, no /fp:fast, no whole-program optimization.
include_guard(GLOBAL)

function(ps2x_add_vu_translation runner)
    cmake_parse_arguments(PARSE_ARGV 1 VUT "" "ELF;VU1_IMAGES;VU0_IMAGES" "")
    if(NOT VUT_ELF OR NOT VUT_VU1_IMAGES OR NOT VUT_VU0_IMAGES)
        message(FATAL_ERROR "ps2x_add_vu_translation: ELF, VU1_IMAGES and VU0_IMAGES are required")
    endif()
    set(generated_dir "${CMAKE_BINARY_DIR}/generated-vu1")
    set(generated_sources "${generated_dir}/vu1n_table.cpp" "${generated_dir}/vu0n_table.cpp")
    foreach(unit_prefix IN ITEMS vu1n vu0n)
        if(unit_prefix STREQUAL "vu1n")
            file(STRINGS "${VUT_VU1_IMAGES}" image_lines REGEX "^image ")
        else()
            file(STRINGS "${VUT_VU0_IMAGES}" image_lines REGEX "^image ")
        endif()
        foreach(image_line IN LISTS image_lines)
            string(REGEX REPLACE "^image ([a-z][a-z0-9_]*).*" "\\1" image_name "${image_line}")
            list(APPEND generated_sources "${generated_dir}/${unit_prefix}_${image_name}.cpp")
        endforeach()
    endforeach()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${VUT_VU1_IMAGES}" "${VUT_VU0_IMAGES}")
    add_custom_command(
        OUTPUT ${generated_sources}
        COMMAND vu1gen --elf "${VUT_ELF}" --images "${VUT_VU1_IMAGES}" --vu0-images "${VUT_VU0_IMAGES}"
                --out "${generated_dir}" --report "${generated_dir}/report.txt"
        DEPENDS vu1gen "${VUT_ELF}" "${VUT_VU1_IMAGES}" "${VUT_VU0_IMAGES}"
        COMMENT "vu1gen: translating the VU1 and VU0 images"
        VERBATIM)
    foreach(programs_target vu1n_programs vu1n_programs_ref)
        add_library(${programs_target} STATIC ${generated_sources})
        target_include_directories(${programs_target} PRIVATE $<TARGET_PROPERTY:ps2_runtime,INTERFACE_INCLUDE_DIRECTORIES>)
        if(MSVC)
            target_compile_options(${programs_target} PRIVATE /fp:precise /bigobj)
        endif()
        target_link_libraries(${programs_target} PUBLIC vu1n_runtime)
        vu1gen_target_defaults(${programs_target})
    endforeach()
    target_compile_definitions(vu1n_programs_ref PRIVATE VU1N_MATH_REFERENCE)
    if(TARGET ${runner})
        target_link_libraries(${runner} PRIVATE vu1n_programs vu1n_runtime ps2x_vu_glue)
    endif()
endfunction()
