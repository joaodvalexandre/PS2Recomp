# The ahead-of-time translator of a game's VU1 and VU0 microprograms to C++ (MKSM: from the project's
# patches/0125; see README.md).
#
#   vu1gen        the generator (C++20, standard library only)
#   vu1n_tests    its unit tests, and those of the runtime part (runtime/)
#   vu1difftest   upstream's VU1 interpreter against the translation on captured launches; only inside a PS2Recomp
#                 build (cmake/ps2recomp.cmake), where ps2_runtime exists
#
# As a project of its own this file builds the targets that need nothing but a C++ compiler; the targets themselves
# are in cmake/targets.cmake. A game's build adds the translation of its images with ps2x_add_vu_translation
# (cmake/translation.cmake).
cmake_minimum_required(VERSION 3.21)

project(ps2x_vu_translator LANGUAGES CXX)

include("${CMAKE_CURRENT_LIST_DIR}/cmake/targets.cmake")
