# ps2xVuTranslator

Translates a game's VU1 and VU0 microprograms to C++ at build time and runs them in place of upstream's interpreter.

- `src/`: the generator `vu1gen` (decoder, flow analysis, emitter, the images file parser). Input: the game's ELF and
  two images files (`config/vu1_images.txt`, `config/vu0_images.txt` of the game: ELF addresses, hashes, entry points).
- `runtime/`: what the translated programs need at run time (`vu1n.h`, `vu1n_api.h`, `vu1n_runtime.cpp`).
- `glue/`: `ps2_vu_translated.h/.cpp`, `ps2xInstallVuTranslation(PS2Runtime &)`: replaces the VIF1 MSCAL/MSCNT
  callbacks and the VU0 VCALLMS path of the runtime with the translated programs, with the interpreter as fallback.
  Environment: `PS2X_VU1`, `PS2X_VU0` (`0`, `1`, `verify`, `verify:<n>`), `PS2X_VU1_DUMP`, `PS2X_VU1_STATS`,
  `PS2X_VU0_STATS`, `PS2X_VU0_IMAGE_DIR`; log tags `[ps2x-vu1]`, `[ps2x-vu0]`.
- `difftest/`: `vu1difftest`, the translation against the interpreter on captured and synthetic launches.
- `tests/`: `vu1n_tests`. The tests of a game's own images files run when the build gives them
  (`-DPS2X_VU1_IMAGES_FILE=... -DPS2X_VU0_IMAGES_FILE=...`).

In a game's CMake:

    ps2x_add_vu_translation(<runner target> ELF <the game's ELF> VU1_IMAGES <file> VU0_IMAGES <file>)

which runs `vu1gen` into the build folder (never the source tree: the sources quote the game's microcode), builds
`vu1n_programs` and links it, the runtime and the glue into the runner. The game calls `ps2xInstallVuTranslation`
once from its override setup. `-DPS2X_BUILD_VU_TRANSLATOR=OFF` leaves the component out.
