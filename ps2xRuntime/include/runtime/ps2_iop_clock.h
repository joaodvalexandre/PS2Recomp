#ifndef PS2_IOP_CLOCK_H
#define PS2_IOP_CLOCK_H

// MKSM: the clock of the IOP thread (PS2Runtime, PS2X_IOP_THREAD).
//
// The IOP runs on a thread of its own, up to whichever is further on: the EE cycles the game thread has accounted, or
// the host time since the thread started, counted in EE cycles from the EE cycle it started at. A game thread that
// falls behind the host clock (a slow frame, a long host call, a load) no longer holds the IOP back, so its sound
// drivers keep the SPU2 fed; a game thread ahead of the host clock still has the IOP follow it, as before.

#include <cstdint>

namespace ps2_iop_clock
{
    constexpr uint64_t EeCyclesPerMillisecond = 294912u; // 294.912 MHz

    // The EE cycle the IOP should have reached: the game thread's count, or the host time when that is further.
    constexpr uint64_t targetEeCycle(uint64_t eeAccounted, uint64_t eeAtStart, uint64_t hostElapsedNs) noexcept
    {
        const uint64_t host = eeAtStart + (hostElapsedNs / 1000u) * EeCyclesPerMillisecond / 1000u;
        return eeAccounted > host ? eeAccounted : host;
    }
}

#endif
