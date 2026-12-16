// Emission of C++ for an analysed VU1 program (vu_flow.h).
//
// One translation unit per image with
//   Vu1nStatus vu1n_run_<image>(VU1State &state, uint8_t *data, Vu1nHost &host, uint32_t entryPc)    (VU1)
//   Vu1nStatus vu0n_run_<image>(VU1State &state, uint8_t *data, uint32_t entryPc)                    (VU0)
// a switch on the entry pc (anything else returns NotHandled before touching anything), a label per pair reached in
// sequence, the delay slot of a branch and the last pair of a launch emitted again after their branch / E bit, goto
// for static branches and a switch for the indirect ones. Every instruction goes through the helpers of
// runtime/vu1n.h. Plus one table unit per unit with vu1nPrograms() or vu0nPrograms().
//
// The output quotes the game's microcode (the image bytes, the disassembly in comments): it goes to a folder
// outside the repository.
#ifndef PS2X_VU1GEN_VU_EMIT_H
#define PS2X_VU1GEN_VU_EMIT_H

#include "images.h"
#include "vu_flow.h"

#include <string>
#include <vector>

namespace vu1gen
{
    // The source of vu1n_<image>.cpp.
    std::string emitProgram(const Image &image, const ProgramFlow &program);

    // The source of vu1n_table.cpp for the given VU1 images, in this order.
    std::string emitTable(const std::vector<const ProgramFlow *> &programs);

    // The source of vu0n_table.cpp for the given VU0 images, in this order (vu0nPrograms()).
    std::string emitVu0Table(const std::vector<const ProgramFlow *> &programs);
}

#endif
