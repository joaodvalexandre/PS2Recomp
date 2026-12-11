#include "MiniTest.h"
#include "runtime/ps2_iop_clock.h"

#include <cstdint>

// MKSM: the clock of the IOP thread (runtime/ps2_iop_clock.h).
void register_ps2_iop_clock_tests()
{
    MiniTest::Case("PS2IopClock", [](TestCase &tc)
    {
        constexpr uint64_t kMs = 1'000'000u;

        tc.Run("the host time counts in EE cycles from the start", [](TestCase &t)
        {
            t.Equals(ps2_iop_clock::targetEeCycle(0u, 0u, kMs), 294912ull, "a millisecond is 294,912 EE cycles");
            t.Equals(ps2_iop_clock::targetEeCycle(0u, 1000u, 1000u * kMs), 1000u + 294912000ull,
                     "a second from EE cycle 1000 should reach 1000 + 294,912,000");
            t.Equals(ps2_iop_clock::targetEeCycle(0u, 0u, 999u), 0ull, "less than a microsecond adds nothing");
        });

        tc.Run("a game thread behind the host clock does not hold the IOP back", [](TestCase &t)
        {
            // the game thread accounted 5 ms of cycles in 20 ms of host time (a slow frame, a load)
            t.Equals(ps2_iop_clock::targetEeCycle(5u * 294912u, 0u, 20u * kMs), 20ull * 294912u,
                     "the IOP should follow the host clock");
        });

        tc.Run("a game thread ahead of the host clock is still followed", [](TestCase &t)
        {
            t.Equals(ps2_iop_clock::targetEeCycle(30u * 294912u, 0u, 20u * kMs), 30ull * 294912u,
                     "the IOP should follow the EE cycles");
        });

        tc.Run("hours of host time do not overflow", [](TestCase &t)
        {
            const uint64_t hours = 100u * 3600u * 1000u * kMs;
            t.Equals(ps2_iop_clock::targetEeCycle(0u, 0u, hours), 100ull * 3600u * 1000u * 294912u,
                     "100 hours should still convert exactly");
        });
    });
}
