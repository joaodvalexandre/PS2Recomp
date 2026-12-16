#pragma once

// MKSM: the VU1 and VU0 microprograms of a game translated to C++ ahead of time (ps2xVuTranslator), run in place of
// upstream's interpreter. Link vu1n_programs (ps2x_add_vu_translation) and call this once from the game's override
// setup, after PS2Memory::initialize() has set the runtime's VU1 callbacks.
//
//   PS2X_VU1=0|1|verify|verify:<n>   PS2X_VU1_DUMP=<folder>   PS2X_VU1_STATS=1
//   PS2X_VU0=0|1|verify|verify:<n>   PS2X_VU0_STATS=1         PS2X_VU0_IMAGE_DIR=<folder>
// Lines are tagged [ps2x-vu1] and [ps2x-vu0].

class PS2Runtime;

void ps2xInstallVu1(PS2Runtime &runtime);
void ps2xInstallVu0(PS2Runtime &runtime);

// Both; false when the build has no translated program for either (the interpreters run).
bool ps2xInstallVuTranslation(PS2Runtime &runtime);
