#include "MiniTest.h"
#include "runtime/ps2_bringup_trace.h"

#include <cstring>
#include <vector>

// MKSM: the bring-up diagnostics (runtime/ps2_bringup_trace.h): the pure parts.
namespace
{
    void put(std::vector<uint8_t> &ram, uint32_t address, uint32_t value)
    {
        std::memcpy(ram.data() + address, &value, sizeof(value));
    }
}

void register_ps2_bringup_trace_tests()
{
    MiniTest::Case("PS2BringupTrace", [](TestCase &tc)
    {
        tc.Run("the watch list takes addresses, word counts and pointers", [](TestCase &t)
        {
            const auto watches = ps2_bringup::parseWatchList("0x1000:8,*2000,3000:100");
            t.Equals(watches.size(), size_t(3), "three entries");
            t.Equals(watches[0].address, 0x1000u, "hex with a 0x prefix");
            t.Equals(watches[0].words, 8u, "the word count after the colon");
            t.IsTrue(!watches[0].indirect, "a plain address");
            t.IsTrue(watches[1].indirect, "a star makes it a pointer");
            t.Equals(watches[1].address, 0x2000u, "hex without a prefix");
            t.Equals(watches[1].words, 4u, "4 words by default");
            t.Equals(watches[2].words, 64u, "at most 64 words");
        });

        tc.Run("the watch list stops at a bad entry and at its capacity", [](TestCase &t)
        {
            t.Equals(ps2_bringup::parseWatchList("zz,1000").size(), size_t(0), "a bad first entry ends the list");
            t.Equals(ps2_bringup::parseWatchList("1000,zz,2000").size(), size_t(1), "a bad entry ends the list");
            t.Equals(ps2_bringup::parseWatchList(nullptr).size(), size_t(0), "no variable");
            t.Equals(ps2_bringup::parseWatchList("1,2,3,4,5,6,7,8,9,A").size(), size_t(8), "eight at most");
            t.Equals(ps2_bringup::parseWatchList("1,2,3", 2u).size(), size_t(2), "a capacity");
        });

        tc.Run("the address list of the call trace", [](TestCase &t)
        {
            const auto addresses = ps2_bringup::parseAddressList("0x1A0000,2B0000,");
            t.Equals(addresses.size(), size_t(2), "two addresses, the trailing comma ignored");
            t.Equals(addresses[0], 0x1A0000u, "first");
            t.Equals(addresses[1], 0x2B0000u, "second");
            t.Equals(ps2_bringup::parseAddressList("1,2,3,4", 3u).size(), size_t(3), "the capacity");
        });

        tc.Run("the backtrace takes words that follow a jal or jalr in the code", [](TestCase &t)
        {
            std::vector<uint8_t> ram(0x200000u, 0u);
            const uint32_t jal = 0x0C000000u | 0x40000u;  // jal 0x100000
            const uint32_t jalr = 0x0000F809u;           // jalr ra, ... (opcode 0, function 9)
            put(ram, 0x100100u, jal);                    // a call at 0x100100: its return address is 0x100108
            put(ram, 0x100200u, jalr);                   // return address 0x100208
            put(ram, 0x100300u, 0x24020001u);            // addiu: not a call, 0x100308 is not a return address
            const uint32_t sp = 0x1F0000u;
            put(ram, sp + 0x00u, 0x100108u);
            put(ram, sp + 0x08u, 0x100308u);             // follows no call
            put(ram, sp + 0x10u, 0x100208u);
            put(ram, sp + 0x18u, 0x100109u);             // misaligned
            put(ram, sp + 0x20u, 0x300000u);             // outside the code range
            const auto frames = ps2_bringup::findCallReturns(ram.data(), sp, 0x100000u, 0x101000u);
            t.Equals(frames.size(), size_t(2), "two frames");
            t.Equals(frames[0], 0x100108u, "the first return address");
            t.Equals(frames[1], 0x100208u, "the second");
            t.Equals(ps2_bringup::findCallReturns(ram.data(), sp, 0x100000u, 0x101000u, 1u).size(), size_t(1),
                     "a frame limit");
        });

        tc.Run("the guest profile counts threads and 64-byte buckets", [](TestCase &t)
        {
            ps2_bringup::GuestProfile profile;
            for (int i = 0; i < 6; ++i)
                profile.sample(3, 0x100010u + static_cast<uint32_t>(i)); // bucket 0x100000
            for (int i = 0; i < 3; ++i)
                profile.sample(5, 0x200040u);                            // bucket 0x200040
            profile.sample(5, 0x300000u);
            t.Equals(profile.samples(), 10u, "ten samples");
            t.Equals(profile.report(),
                     std::string("samples=10 threads: 3=60% 5=40% top: 0x100000=60.0% 0x200040=30.0% 0x300000=10.0%"),
                     "the report");
            profile.clear();
            t.Equals(profile.samples(), 0u, "cleared");
        });
    });
}
