#pragma once

// MKSM: the bring-up diagnostics of a recompiled game, in the runtime for any game (moved from the MKSM override
// module; the game module keeps its MKSM_* names as aliases of these PS2X_* variables).
//
//   PS2X_TRACE_CALLS=0xADDR,...   counts the calls of up to 32 guest functions, logs the first eight of each (a0..a3, ra)
//                                 and, every PS2X_TRACE_SUMMARY calls (3000) of the first one, a summary: counts, time,
//                                 the busiest callers, the watches, the guest threads and the GS display registers
//   PS2X_TRACE_STRINGS=1          also the 40 bytes at a0 of those first calls
//   PS2X_TRACE_WATCH=[*]0xADDR[:words],...   guest memory words printed with each summary ("*": the address holds a pointer)
//   PS2X_PROFILE=1                a host thread samples the running guest thread and its pc every millisecond;
//                                 every ten seconds the share per thread and the hottest 64-byte code buckets
//   PS2X_PROFILE=host             (Windows) samples the host call stack of the game thread (PS2X_PROFILE_THREAD=<name>
//                                 another named thread) every 2 ms; the hottest functions by leaf and inclusive
// Lines are tagged [ps2x-calls], [ps2x-watch], [ps2x-threads], [ps2x-gs], [ps2x-prof], [ps2x-hostprof].
// The parsers and the aggregations below have no dependencies: the tests run them without a game.

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

class PS2Runtime;

namespace ps2_bringup
{
    struct WatchRange
    {
        uint32_t address = 0;
        uint32_t words = 0;
        bool indirect = false; // "*0xADDR": the address holds a pointer to the words
    };

    // "0x1000:8,*0x2000,3000:2" (hex addresses, optional ":words", 4 by default, at most 64): stops at the first
    // entry that does not start with an address; at most `capacity` entries.
    std::vector<WatchRange> parseWatchList(const char *list, size_t capacity = 8u);

    // Comma separated hex addresses ("0x1000,2000"), at most `capacity`; stops at the first that does not parse.
    std::vector<uint32_t> parseAddressList(const char *list, size_t capacity = 32u);

    // The game's code: return addresses are only taken from [start, end). 0 for both: from 0x100000 to the end of RAM.
    void setCodeRange(uint32_t start, uint32_t end);

    // The words from `sp` up that point just after a jal or jalr in the code range: a heuristic backtrace.
    std::vector<uint32_t> findCallReturns(const uint8_t *rdram, uint32_t sp, uint32_t codeStart, uint32_t codeEnd,
                                          size_t maxFrames = 12u, uint32_t scanBytes = 0x800u);

    // The samples of PS2X_PROFILE=1.
    class GuestProfile
    {
    public:
        void sample(int runningThread, uint32_t pc);
        [[nodiscard]] uint32_t samples() const noexcept { return m_samples; }
        // " samples=N threads: id=P% ... top: 0xBUCKET=P% ..." (at most 16 buckets), without the tag.
        [[nodiscard]] std::string report() const;
        void clear();

    private:
        std::map<uint32_t, uint32_t> m_buckets;
        std::map<int, uint32_t> m_threads;
        uint32_t m_samples = 0;
    };

    void printGsDisplay(PS2Runtime *runtime);
    // `unit` says what `stamp` counts ("call", "second").
    void printThreads(PS2Runtime *runtime, const char *unit, uint32_t stamp);

    // Reads the PS2X_* variables above and installs what they ask for; call once after the game's functions are
    // registered (the call trace replaces the functions it traces).
    void install(PS2Runtime &runtime);
}
