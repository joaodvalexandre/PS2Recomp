#include "MiniTest.h"
#include "runtime/ps2_guest_trace.h"

#include <cstdint>
#include <string>
#include <thread>

// MKSM: the ring of the runtime's own guest writes (runtime/ps2_guest_trace.h, PS2X_TRACE_GUEST_WRITES).
void register_ps2_guest_trace_tests()
{
    MiniTest::Case("PS2GuestTrace", [](TestCase &tc)
    {
        tc.Run("nothing is recorded while it is off", [](TestCase &t)
        {
            auto &r = ps2_guest_trace::ring();
            r.setEnabled(false);
            r.clear();
            r.record("iop-write", 0x100000u, 16u);
            t.Equals(r.last(10).size(), static_cast<size_t>(0), "a disabled ring should stay empty");
        });

        tc.Run("entries that overlap a range are found, others are not", [](TestCase &t)
        {
            auto &r = ps2_guest_trace::ring();
            r.setEnabled(true);
            r.clear();
            r.record("iop-write", 0x1000u, 0x100u);  // [0x1000, 0x1100)
            r.record("malloc", 0x2000u, 0x10u);      // [0x2000, 0x2010)
            r.record("free", 0x3000u, 0u);           // a zero size counts as one byte
            t.Equals(r.overlapping(0x10FFu, 0x1101u).size(), static_cast<size_t>(1), "the last byte of the first write");
            t.Equals(r.overlapping(0x1100u, 0x2000u).size(), static_cast<size_t>(0), "the gap between two entries");
            t.Equals(r.overlapping(0x2008u, 0x2009u).size(), static_cast<size_t>(1), "inside the second entry");
            t.Equals(r.overlapping(0x3000u, 0x3001u).size(), static_cast<size_t>(1), "a zero-size entry is one byte");
            t.Equals(r.overlapping(0u, 0xFFFFFFFFu).size(), static_cast<size_t>(3), "the whole space finds all three");
            r.setEnabled(false);
        });

        tc.Run("the ring keeps the newest entries, oldest first", [](TestCase &t)
        {
            auto &r = ps2_guest_trace::ring();
            r.setEnabled(true);
            r.clear();
            const uint32_t total = static_cast<uint32_t>(ps2_guest_trace::kCapacity) + 10u;
            for (uint32_t i = 0; i < total; ++i)
                r.record("iop-write", 0x10000u + i * 0x10u, 4u);
            const auto all = r.overlapping(0u, 0xFFFFFFFFu);
            t.Equals(all.size(), ps2_guest_trace::kCapacity, "the ring holds its capacity");
            t.Equals(all.front().address, 0x10000u + 10u * 0x10u, "the 10 oldest were overwritten");
            t.Equals(all.back().address, 0x10000u + (total - 1u) * 0x10u, "the newest is last");
            const auto tail = r.last(3);
            t.Equals(tail.size(), static_cast<size_t>(3), "last(3) returns three");
            t.Equals(tail.back().address, all.back().address, "last() ends with the newest");
            r.setEnabled(false);
        });

        tc.Run("threads get different indexes and the text names the entry", [](TestCase &t)
        {
            auto &r = ps2_guest_trace::ring();
            r.setEnabled(true);
            r.clear();
            r.record("game", 0x4000u, 4u);
            std::thread other([&r] { r.record("iop-write", 0x4010u, 4u); });
            other.join();
            const auto e = r.last(2);
            t.Equals(e.size(), static_cast<size_t>(2), "both writes are recorded");
            t.IsTrue(e[0].thread != e[1].thread, "the two threads should have different indexes");
            const std::string text = ps2_guest_trace::describeAround("a0", 0x4010u, 0x20u, 0x20u);
            t.IsTrue(text.find("iop-write 0x4010+0x4") != std::string::npos, "the report names the IOP write");
            t.IsTrue(text.find("[guest-trace] a0 ") == 0, "and starts with the register's label");
            r.setEnabled(false);
        });
    });
}
