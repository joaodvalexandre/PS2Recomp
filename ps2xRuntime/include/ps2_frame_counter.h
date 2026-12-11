#pragma once

// MKSM: frame counter for the window title. A displayed frame is a vertical blank at which a display buffer register
// (DISPFB1 or DISPFB2) differs from its value at the previous vertical blank. The registers change through several
// paths (privileged register stores, the sceGsPutDispEnv and sceGsSwapDBuff handlers, GIF packets), so the counter
// samples them once per vertical blank instead of hooking the writes; at most one flip per vblank can be seen anyway.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ps2_frame_counter
{
    struct State
    {
        std::atomic<uint64_t> frames{0};
        uint64_t lastDispfb1 = 0;
        uint64_t lastDispfb2 = 0;
        bool primed = false;
    };

    inline State &state()
    {
        static State instance;
        return instance;
    }

    // Before the EE thread starts.
    inline void reset()
    {
        State &s = state();
        s.frames.store(0u, std::memory_order_relaxed);
        s.lastDispfb1 = 0;
        s.lastDispfb2 = 0;
        s.primed = false;
    }

    // MKSM: the host time (steady clock, nanoseconds) of the last displayed frames, for a frame-time graph: a ring
    // written by the EE thread, read by the host window's.
    constexpr size_t kFlipTimeCount = 512u;
    struct FlipTimes
    {
        std::atomic<uint64_t> ns[kFlipTimeCount];
        std::atomic<uint64_t> count{0};
    };

    inline FlipTimes &flipTimes()
    {
        static FlipTimes instance;
        return instance;
    }

    inline void noteFlipTime(uint64_t ns)
    {
        FlipTimes &f = flipTimes();
        const uint64_t index = f.count.load(std::memory_order_relaxed);
        f.ns[index % kFlipTimeCount].store(ns, std::memory_order_relaxed);
        f.count.store(index + 1u, std::memory_order_release);
    }

    // Copies the most recent flip times (at most n), oldest first; returns how many were copied.
    inline size_t recentFlipTimes(uint64_t *out, size_t n)
    {
        FlipTimes &f = flipTimes();
        const uint64_t count = f.count.load(std::memory_order_acquire);
        const size_t copied = static_cast<size_t>(std::min<uint64_t>({count, n, kFlipTimeCount - 1u}));
        for (size_t i = 0; i < copied; ++i)
            out[i] = f.ns[(count - copied + i) % kFlipTimeCount].load(std::memory_order_relaxed);
        return copied;
    }

    inline uint64_t steadyNanoseconds()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    // Called by the EE scheduler at every vertical blank, on the EE thread.
    inline void noteVBlank(uint64_t dispfb1, uint64_t dispfb2)
    {
        State &s = state();
        if (s.primed && (dispfb1 != s.lastDispfb1 || dispfb2 != s.lastDispfb2))
        {
            s.frames.fetch_add(1u, std::memory_order_relaxed);
            noteFlipTime(steadyNanoseconds()); // MKSM: for the frame-time graph
        }
        s.lastDispfb1 = dispfb1;
        s.lastDispfb2 = dispfb2;
        s.primed = true;
    }

    inline uint64_t displayedFrames()
    {
        return state().frames.load(std::memory_order_relaxed);
    }

    // MKSM: the name the window title starts with. A game override sets the game's name, before the host loop starts;
    // left empty, the title starts with the runner's ("PS2-Recomp | <ELF>").
    inline std::string &titleName()
    {
        static std::string name;
        return name;
    }

    // MKSM: the window title is the name alone, without the frame counter (a game override's choice, before the host
    // loop starts).
    inline bool &plainTitle()
    {
        static bool plain = false;
        return plain;
    }

    // "<base> | frame 1234 | 50.0 fps"
    inline std::string windowTitle(const std::string &base, uint64_t frames, double fps)
    {
        char suffix[64];
        std::snprintf(suffix, sizeof(suffix), " | frame %llu | %.1f fps",
                      static_cast<unsigned long long>(frames), fps);
        return base + suffix;
    }

    // Frame rate over the last refresh interval; refresh() returns true when the title should be updated.
    class RateTracker
    {
    public:
        bool refresh(uint64_t frames, double now, double interval = 0.5)
        {
            if (!m_started)
            {
                m_started = true;
                m_lastFrames = frames;
                m_lastTime = now;
                return true;
            }
            const double elapsed = now - m_lastTime;
            if (elapsed < interval)
                return false;
            const uint64_t advanced = frames >= m_lastFrames ? frames - m_lastFrames : 0u;
            m_fps = elapsed > 0.0 ? static_cast<double>(advanced) / elapsed : 0.0;
            m_lastFrames = frames;
            m_lastTime = now;
            return true;
        }

        double fps() const { return m_fps; }

    private:
        bool m_started = false;
        uint64_t m_lastFrames = 0u;
        double m_lastTime = 0.0;
        double m_fps = 0.0;
    };
}
