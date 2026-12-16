// VU0 launches: upstream's interpreter built for VU0 (VU1Interpreter::Unit::VU0, run exactly as
// PS2Runtime::executeVU0Microprogram runs it) against the translated VU0 programs (vu0nPrograms), on synthetic
// states and data memories.
#ifndef PS2X_VU1DIFF_VU0_H
#define PS2X_VU1DIFF_VU0_H

#include <cstdint>
#include <string>

namespace vu1diff
{
    struct Vu0Options
    {
        std::string dumpPath;    // 4 KB of VU0 micro memory followed by 4 KB of VU0 data memory (taken in the game)
        std::string imagesPath;  // config/vu0_images.txt, for the pairs each entry can reach ("" for none)
        uint64_t launches = 20000; // per entry
        uint64_t seed = 1;
        int64_t onlyEntry = -1;  // run this entry only
        bool bench = false;
        bool coverage = false;
        uint32_t repeat = 3;     // --bench: best of this many runs of each launch
        uint32_t fault = 0;      // damage one translated result in this many (checks the comparison), 0: none
        uint32_t maxReport = 10;
    };

    // Returns the exit code: 0 when every compared launch is equal (and, with a fault rate, when exactly the damaged
    // launches were reported).
    int runVu0(const Vu0Options &options);
}

#endif
