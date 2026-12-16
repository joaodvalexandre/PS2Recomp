# The targets of ps2xVuTranslator (MKSM: patches/0125). Included by ../CMakeLists.txt (the folder as a project of its own) and by
# ps2recomp.cmake (inside a PS2Recomp build), so every path is absolute and the outputs go to <build>/vu1gen.
get_filename_component(VU1GEN_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(VU1GEN_OUTPUT_DIR "${CMAKE_BINARY_DIR}/vu1gen")

function(vu1gen_target_defaults target)
    set_target_properties(${target} PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        ARCHIVE_OUTPUT_DIRECTORY "${VU1GEN_OUTPUT_DIR}"
        RUNTIME_OUTPUT_DIRECTORY "${VU1GEN_OUTPUT_DIR}"
        INTERPROCEDURAL_OPTIMIZATION OFF)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
        # Standard C file functions without the CRT's deprecation warnings.
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        # SSE4.1 for the arithmetic of runtime/vu1n.h (MSVC needs no flag); the runtime of PS2Recomp wants it too
        target_compile_options(${target} PRIVATE -Wall -Wextra -msse4.1 -frounding-math -ffp-contract=off)
    endif()
endfunction()

# The generator's parts, as a library: the unit tests and vu1difftest use them too.
add_library(vu1gen_core STATIC
    "${VU1GEN_DIR}/src/images.cpp"
    "${VU1GEN_DIR}/src/listing.cpp"
    "${VU1GEN_DIR}/src/vu_decode.cpp"
    "${VU1GEN_DIR}/src/vu_emit.cpp"
    "${VU1GEN_DIR}/src/vu_flow.cpp"
)
target_include_directories(vu1gen_core PUBLIC "${VU1GEN_DIR}/src")
vu1gen_target_defaults(vu1gen_core)

add_executable(vu1gen
    "${VU1GEN_DIR}/src/main.cpp"
)
target_link_libraries(vu1gen PRIVATE vu1gen_core)
vu1gen_target_defaults(vu1gen)

# The part of the translated programs' runtime that is not generated (the XGKICK packet walk, the launch wrapper with
# the MXCSR guard). It refers to vu1nPrograms(), which the generated table defines.
add_library(vu1n_runtime STATIC
    "${VU1GEN_DIR}/runtime/vu1n_runtime.cpp"
)
target_include_directories(vu1n_runtime PUBLIC "${VU1GEN_DIR}/runtime")
vu1gen_target_defaults(vu1n_runtime)
if(MSVC)
    # Never /fp:fast next to the translated arithmetic, whatever the profile of the build says.
    target_compile_options(vu1n_runtime PRIVATE /fp:precise)
endif()

add_executable(vu1n_tests
    "${VU1GEN_DIR}/tests/test_main.cpp"
    "${VU1GEN_DIR}/tests/decode_tests.cpp"
    "${VU1GEN_DIR}/tests/images_tests.cpp"
    "${VU1GEN_DIR}/tests/math_tests.cpp"
    "${VU1GEN_DIR}/tests/runtime_tests.cpp"
)
# A game's own images files add the tests of their contents.
set(PS2X_VU1_IMAGES_FILE "" CACHE FILEPATH "The game's VU1 images file (config/vu1_images.txt): its tests run when given")
set(PS2X_VU0_IMAGES_FILE "" CACHE FILEPATH "The game's VU0 images file (config/vu0_images.txt): its tests run when given")
if(PS2X_VU1_IMAGES_FILE)
    target_compile_definitions(vu1n_tests PRIVATE "VU1GEN_IMAGES_FILE=\"${PS2X_VU1_IMAGES_FILE}\"")
endif()
if(PS2X_VU0_IMAGES_FILE)
    target_compile_definitions(vu1n_tests PRIVATE "VU1GEN_VU0_IMAGES_FILE=\"${PS2X_VU0_IMAGES_FILE}\"")
endif()
target_link_libraries(vu1n_tests PRIVATE vu1gen_core vu1n_runtime)
vu1gen_target_defaults(vu1n_tests)

# Inside a PS2Recomp build: the differential test. ps2_runtime holds upstream's VU1 interpreter, compiled with the
# flags of the build tree's profile; it is the oracle.
if(TARGET ps2_runtime)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        # ps2xRuntime/cmake/ReleaseMode.cmake compiles the runtime /fp:fast /arch:AVX2 in this configuration: the
        # compiler may then fuse and reorder the interpreter's arithmetic.
        message(WARNING "vu1difftest: in the Release configuration upstream's VU1 interpreter is compiled /fp:fast. "
                        "It is the reference of the translation only as the quick profile compiles it (RelWithDebInfo, /fp:precise).")
    endif()
    # The translated programs of a game: ps2x_add_vu_translation (translation.cmake) makes vu1n_programs and
    # vu1n_programs_ref from the game's ELF and images files (PS2X_VU_ELF, PS2X_VU1_IMAGES_FILE and
    # PS2X_VU0_IMAGES_FILE); without them empty tables stand in and vu1difftest runs the oracle side only.
    set(PS2X_VU_ELF "" CACHE FILEPATH "The game's ELF to translate the VU images of; empty: no translation")
    include("${CMAKE_CURRENT_LIST_DIR}/translation.cmake")
    if(PS2X_VU_ELF AND PS2X_VU1_IMAGES_FILE AND PS2X_VU0_IMAGES_FILE)
        ps2x_add_vu_translation(ps2EntryRunner ELF "${PS2X_VU_ELF}"
                                VU1_IMAGES "${PS2X_VU1_IMAGES_FILE}" VU0_IMAGES "${PS2X_VU0_IMAGES_FILE}")
    else()
        add_library(vu1n_programs STATIC
            "${VU1GEN_DIR}/difftest/no_programs.cpp"
        )
        target_link_libraries(vu1n_programs PUBLIC vu1n_runtime)
        vu1gen_target_defaults(vu1n_programs)
    endif()

    set(VU1GEN_DIFFTESTS vu1difftest)
    if(TARGET vu1n_programs_ref)
        list(APPEND VU1GEN_DIFFTESTS vu1difftest_ref)
    endif()
    foreach(difftest IN LISTS VU1GEN_DIFFTESTS)
        add_executable(${difftest}
            "${VU1GEN_DIR}/difftest/captures.cpp"
            "${VU1GEN_DIR}/difftest/checks.cpp"
            "${VU1GEN_DIR}/difftest/launch.cpp"
            "${VU1GEN_DIR}/difftest/oracle.cpp"
            "${VU1GEN_DIR}/difftest/synthetic.cpp"
            "${VU1GEN_DIR}/difftest/vu0.cpp"
            "${VU1GEN_DIR}/difftest/vu1difftest.cpp"
        )
        if(difftest STREQUAL "vu1difftest_ref")
            target_link_libraries(${difftest} PRIVATE vu1gen_core vu1n_programs_ref vu1n_runtime ps2_runtime)
        else()
            target_link_libraries(${difftest} PRIVATE vu1gen_core vu1n_programs vu1n_runtime ps2_runtime)
        endif()
        vu1gen_target_defaults(${difftest})
        if(MSVC)
            # As upstream's ps2x_tests: the interpreter's objects are large.
            target_link_options(${difftest} PRIVATE "/STACK:8388608")
        endif()
        if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
            ps2x_stage_ffmpeg_runtime_dlls(${difftest})
        endif()
    endforeach()
endif()

# The glue: ps2xInstallVuTranslation (replaces the runtime's VIF1 and VU0 callbacks with the translated programs).
# Part of a PS2Recomp build; the runner links it with vu1n_programs (ps2x_add_vu_translation).
if(TARGET ps2_runtime)
    add_library(ps2x_vu_glue STATIC
        "${VU1GEN_DIR}/glue/ps2_vu_translated.cpp"
        "${VU1GEN_DIR}/glue/ps2_vu1_translated.cpp"
        "${VU1GEN_DIR}/glue/ps2_vu0_translated.cpp"
    )
    target_include_directories(ps2x_vu_glue PUBLIC "${VU1GEN_DIR}/glue" "${VU1GEN_DIR}/runtime")
    target_include_directories(ps2x_vu_glue PRIVATE $<TARGET_PROPERTY:ps2_runtime,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(ps2x_vu_glue PUBLIC vu1n_runtime)
    vu1gen_target_defaults(ps2x_vu_glue)

    # The glue with a fake program table and micro memory (the generated tables are not linked: the test defines them).
    add_executable(vu1n_glue_tests
        "${VU1GEN_DIR}/tests/test_main.cpp"
        "${VU1GEN_DIR}/tests/glue_tests.cpp"
    )
    target_include_directories(vu1n_glue_tests PRIVATE "${VU1GEN_DIR}/tests")
    target_link_libraries(vu1n_glue_tests PRIVATE ps2x_vu_glue vu1n_runtime ps2_runtime)
    vu1gen_target_defaults(vu1n_glue_tests)
    if(MSVC)
        target_link_options(vu1n_glue_tests PRIVATE "/STACK:8388608")
    endif()
    if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
        ps2x_stage_ffmpeg_runtime_dlls(vu1n_glue_tests)
    endif()
endif()
