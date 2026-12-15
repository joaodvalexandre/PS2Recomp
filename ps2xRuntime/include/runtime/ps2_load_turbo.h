#ifndef PS2_LOAD_TURBO_H
#define PS2_LOAD_TURBO_H

// MKSM: PS2X_LOAD_TURBO. Many games load a little per frame and wait for the next vertical blank in between, so a
// load lasts as many frames as it has steps, whatever the host's speed. While the picture on screen does not change
// (no display buffer flip for a few vertical blanks: a load, a still screen), the vertical blanks may come faster than
// the video rate: the EE scheduler shortens its idle wait for the next one to a fraction of the period, and the first
// new frame on screen ends it. Pure: the scheduler feeds it the displayed frame count at each vertical blank.

#include <cstdint>
#include <cstdlib>

namespace ps2_load_turbo
{
    struct Config
    {
        bool enabled = false;
        uint32_t stillVblanks = 15;   // vertical blanks without a new frame before the turbo starts (0.25 s at 60 Hz)
        uint32_t speed = 16;          // the idle wait for a vertical blank is the period divided by this
        uint32_t maxVblanks = 60u * 60u; // a turbo longer than this (a minute of game time) stops until the next frame
    };

    // PS2X_LOAD_TURBO: unset, empty or "0" off; "1" on at the default speed; "<n>" (2 to 64) on at n times the rate.
    inline Config configFromValue(const char *value)
    {
        Config config;
        if (value == nullptr || value[0] == '\0' || (value[0] == '0' && value[1] == '\0'))
            return config;
        config.enabled = true;
        if (value[0] == '1' && value[1] == '\0')
            return config;
        char *end = nullptr;
        const long n = std::strtol(value, &end, 10);
        if (end != value && *end == '\0' && n >= 2 && n <= 64)
            config.speed = static_cast<uint32_t>(n);
        return config;
    }

    class Rule
    {
    public:
        explicit Rule(Config config = {}) : m_config(config) {}

        void configure(Config config)
        {
            m_config = config;
            m_active = false;
        }

        [[nodiscard]] const Config &config() const noexcept { return m_config; }

        // Called at every vertical blank with the count of frames shown so far. Returns whether the turbo is on until
        // the next vertical blank.
        bool onVBlank(uint64_t displayedFrames)
        {
            if (!m_primed || displayedFrames != m_lastFrames)
            {
                m_primed = true;
                m_lastFrames = displayedFrames;
                m_still = 0;
                m_active = false;
                return false;
            }
            if (m_still < UINT32_MAX)
                ++m_still;
            const bool active = m_config.enabled && m_still >= m_config.stillVblanks &&
                                m_still - m_config.stillVblanks < m_config.maxVblanks;
            if (active && !m_active)
                ++m_turbos;
            if (active)
                ++m_fastVblanks;
            m_active = active;
            return active;
        }

        [[nodiscard]] bool active() const noexcept { return m_active; }
        [[nodiscard]] uint32_t stillVblanks() const noexcept { return m_still; }
        [[nodiscard]] uint64_t turbos() const noexcept { return m_turbos; }           // times it started
        [[nodiscard]] uint64_t fastVblanks() const noexcept { return m_fastVblanks; } // vertical blanks it ran

    private:
        Config m_config;
        bool m_primed = false;
        bool m_active = false;
        uint64_t m_lastFrames = 0;
        uint32_t m_still = 0;
        uint64_t m_turbos = 0;
        uint64_t m_fastVblanks = 0;
    };
}

#endif
