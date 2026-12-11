#pragma once

// MKSM: periodic pictures of what the window shows. PS2X_SHOT_DIR=<folder> saves the presented picture (the
// frontend's packed RGBA copy, before scaling) as t<seconds>_f<frames>.png every PS2X_SHOT_EVERY seconds (4 by
// default), from inside the process: it works with the screen locked or the window covered, where a capture of the
// window comes out white. The PNG is written on a thread of its own.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace ps2_picture_shots
{
    struct Settings
    {
        std::string folder; // empty: off
        double every = 4.0;
    };

    inline Settings fromEnvironment()
    {
        Settings settings;
        if (const char *folder = std::getenv("PS2X_SHOT_DIR"))
            settings.folder = folder;
        if (const char *every = std::getenv("PS2X_SHOT_EVERY"))
        {
            const double value = std::atof(every);
            if (value > 0.0)
                settings.every = value;
        }
        return settings;
    }

    // The next picture is due when the time reaches the next multiple of the interval after the last one (the first
    // at once); a late frame does not shift the later ones.
    inline bool due(double now, double &next, double every)
    {
        if (now < next)
            return false;
        next = (std::floor(now / every) + 1.0) * every;
        return true;
    }

    inline std::string fileName(double seconds, uint64_t frames)
    {
        char name[64];
        std::snprintf(name, sizeof(name), "t%06.1f_f%06llu.png", seconds, static_cast<unsigned long long>(frames));
        return name;
    }
}
