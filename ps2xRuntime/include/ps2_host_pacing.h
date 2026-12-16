#pragma once

#include <atomic>

// MKSM: how the window paces its frames. By default it draws on raylib's 60 Hz timer, which drifts against the
// game's vertical blank (59.94 Hz): now and then a game frame is shown twice or not at all, and without vertical sync
// the picture tears. A game override can pace the window to the game instead: one window frame per vertical blank of
// the game, presented with vertical sync (no frame cap). On a variable-refresh monitor the screen then refreshes with
// the game; on a fixed 120 or 60 Hz one every frame lasts as long; on 144 Hz frames alternate between two and three
// refreshes, without tearing.
inline std::atomic<bool> &ps2HostPaceToGame()
{
    static std::atomic<bool> pace{false};
    return pace;
}

// MKSM: when the window is not paced to the game, the most frames it draws a second (0: no cap) and whether it
// presents them with vertical sync. The game still runs at its own rate: a higher limit only draws its pictures more
// often (the overlay, and a shorter wait for the next refresh). A cap above the monitor's refresh rate draws without
// vertical sync, which could not reach it (the picture may tear).
inline std::atomic<int> &ps2HostFrameCap()
{
    static std::atomic<int> cap{60};
    return cap;
}
inline std::atomic<bool> &ps2HostVsync()
{
    static std::atomic<bool> vsync{false};
    return vsync;
}

// The longest the window waits for the game's next vertical blank before drawing anyway (a stalled game), seconds.
constexpr double kPs2HostPaceTimeout = 0.05;
