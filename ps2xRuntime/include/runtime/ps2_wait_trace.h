#ifndef PS2_WAIT_TRACE_H
#define PS2_WAIT_TRACE_H

// MKSM: PS2X_TRACE_WAITS=1. Sums, per second, the host time the EE game thread spends waiting, by kind: the
// scheduler idle in waitForEvent (by what ended the wait) and each guest thread blocked in a syscall wait
// (semaphore, event flag, sleep, vsync, external). One line per key per second, "[ps2x-waits]". Pure: no clock, no I/O.

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ps2_wait_trace
{
    struct Entry
    {
        uint64_t totalNs = 0;
        uint64_t count = 0;
        uint64_t maxNs = 0;
    };

    class WaitSums
    {
    public:
        void add(const std::string &key, uint64_t ns)
        {
            Entry &e = m_entries[key];
            e.totalNs += ns;
            ++e.count;
            if (ns > e.maxNs)
                e.maxNs = ns;
        }

        // The second is over when nowNs is a second or more past the start of the window.
        [[nodiscard]] bool due(uint64_t nowNs) const noexcept
        {
            return nowNs - m_windowStartNs >= 1'000'000'000ull;
        }

        // One line per key, longest total first; clears the window and starts the next at nowNs.
        std::vector<std::string> flush(uint64_t nowNs)
        {
            std::vector<std::pair<std::string, Entry>> sorted(m_entries.begin(), m_entries.end());
            std::stable_sort(sorted.begin(), sorted.end(),
                             [](const auto &a, const auto &b) { return a.second.totalNs > b.second.totalNs; });
            std::vector<std::string> lines;
            for (const auto &[key, e] : sorted)
            {
                lines.push_back("[ps2x-waits] " + key + " total_ms=" + format(e.totalNs) + " n=" +
                                std::to_string(e.count) + " max_ms=" + format(e.maxNs));
            }
            m_entries.clear();
            m_windowStartNs = nowNs;
            return lines;
        }

        void start(uint64_t nowNs) noexcept { m_windowStartNs = nowNs; }
        [[nodiscard]] const std::map<std::string, Entry> &entries() const noexcept { return m_entries; }

        // Milliseconds with one decimal ("16.7"), from nanoseconds.
        static std::string format(uint64_t ns)
        {
            const uint64_t tenths = (ns + 50'000ull) / 100'000ull;
            return std::to_string(tenths / 10u) + "." + std::to_string(tenths % 10u);
        }

    private:
        std::map<std::string, Entry> m_entries;
        uint64_t m_windowStartNs = 0;
    };
}

#endif
