# Adds the targets of ps2xVuTranslator to a PS2Recomp build with the project hook. Configure that build with
#
#   -DCMAKE_PROJECT_PS2Runtime_INCLUDE=<repository>/ps2xVuTranslator/cmake/ps2recomp.cmake
#
# CMake then includes this file as the last step of project(PS2Runtime ...) in ps2xRuntime/CMakeLists.txt. The call
# deferred here runs at the end of that file, when ps2_runtime exists: upstream's VU1 interpreter, built with the
# flags of the profile, is the oracle of vu1difftest. (A deferred call cannot add a subdirectory, so the targets are
# defined by an included file, in the scope of ps2xRuntime.)
include_guard(GLOBAL)

set(PS2X_VU1GEN_CMAKE_DIR "${CMAKE_CURRENT_LIST_DIR}")

function(ps2x_vu_translator_add_targets)
    include("${PS2X_VU1GEN_CMAKE_DIR}/targets.cmake")
endfunction()

cmake_language(DEFER CALL ps2x_vu_translator_add_targets)
