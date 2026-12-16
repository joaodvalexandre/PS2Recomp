#pragma once

// MKSM: PS2X_TRACE_GUEST_WRITES=1 keeps a ring of the guest-memory writes and allocations the runtime itself makes
// (the IOP's writes into EE RAM, guestMalloc / guestFree) so that the first "missing-target" report can say which of
// them touched the memory the bad branch came from. Off by default: record() is one relaxed atomic load then.
// See docs/research/2026-12-07-heap-jumps.md.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace ps2_guest_trace
{
    struct Entry
    {
        uint64_t sequence = 0;
        uint32_t address = 0;
        uint32_t size = 0;
        uint32_t thread = 0; // small index, in the order the threads first recorded
        const char *op = ""; // a string literal
    };

    constexpr size_t kCapacity = 512;

    class Ring
    {
    public:
        bool enabled() const noexcept { return m_enabled.load(std::memory_order_relaxed); }

        void setEnabled(bool on) noexcept { m_enabled.store(on, std::memory_order_relaxed); }

        void clear()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_count = 0;
            m_next = 0;
        }

        void record(const char *op, uint32_t address, uint32_t size)
        {
            if (!enabled())
                return;
            static std::atomic<uint32_t> s_nextThread{0};
            thread_local const uint32_t t_thread = s_nextThread.fetch_add(1u, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(m_mutex);
            Entry &e = m_entries[m_next];
            e.sequence = ++m_sequence;
            e.address = address;
            e.size = size;
            e.thread = t_thread;
            e.op = op;
            m_next = (m_next + 1u) % kCapacity;
            if (m_count < kCapacity)
                ++m_count;
        }

        // The recorded entries (oldest first) whose range [address, address + size) overlaps [lo, hi).
        std::vector<Entry> overlapping(uint32_t lo, uint32_t hi) const
        {
            std::vector<Entry> out;
            std::lock_guard<std::mutex> lock(m_mutex);
            const size_t first = (m_count < kCapacity) ? 0u : m_next;
            for (size_t i = 0; i < m_count; ++i)
            {
                const Entry &e = m_entries[(first + i) % kCapacity];
                const uint64_t end = static_cast<uint64_t>(e.address) + (e.size ? e.size : 1u);
                if (e.address < hi && end > lo)
                    out.push_back(e);
            }
            return out;
        }

        // The last `count` entries, oldest first.
        std::vector<Entry> last(size_t count) const
        {
            std::vector<Entry> out;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (count > m_count)
                count = m_count;
            const size_t first = (m_count < kCapacity) ? 0u : m_next;
            for (size_t i = m_count - count; i < m_count; ++i)
                out.push_back(m_entries[(first + i) % kCapacity]);
            return out;
        }

    private:
        mutable std::mutex m_mutex;
        std::atomic<bool> m_enabled{[]
                                    {
                                        const char *v = std::getenv("PS2X_TRACE_GUEST_WRITES");
                                        return v && *v && *v != '0';
                                    }()};
        Entry m_entries[kCapacity];
        size_t m_count = 0;
        size_t m_next = 0;
        uint64_t m_sequence = 0;
    };

    inline Ring &ring()
    {
        static Ring r;
        return r;
    }

    inline std::string format(const Entry &e)
    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "#%llu t%u %s 0x%X+0x%X", static_cast<unsigned long long>(e.sequence), e.thread,
                      e.op, e.address, e.size);
        return buf;
    }

    // One line per entry that overlaps [centre - before, centre + after), prefixed with `label`.
    inline std::string describeAround(const char *label, uint32_t centre, uint32_t before, uint32_t after)
    {
        std::string out;
        const uint32_t lo = centre > before ? centre - before : 0u;
        const uint32_t hi = centre > 0xFFFFFFFFu - after ? 0xFFFFFFFFu : centre + after;
        for (const Entry &e : ring().overlapping(lo, hi))
        {
            out += "[guest-trace] ";
            out += label;
            out += " ";
            out += format(e);
            out += "\n";
        }
        return out;
    }
}
