#pragma once

#include <atomic>

#include "ps2_host_aspect.h"

// MKSM: a game override can draw over the picture (a settings screen, a notice): the window loop calls the overlay on
// the window's thread after the picture and the debug panel, between BeginDrawing and EndDrawing, with the window's
// size and the rectangle the picture fills in it. The overlay draws with raylib and reads the keyboard, mouse and pads
// itself; keeping that input from the game is the override's business.
using Ps2HostOverlayFn = void (*)(float windowWidth, float windowHeight, const Ps2HostPictureRect &picture);

inline std::atomic<Ps2HostOverlayFn> &ps2HostOverlaySlot()
{
    static std::atomic<Ps2HostOverlayFn> overlay{nullptr};
    return overlay;
}

// nullptr removes the overlay.
inline void ps2SetHostOverlay(Ps2HostOverlayFn overlay)
{
    ps2HostOverlaySlot().store(overlay, std::memory_order_release);
}

inline void ps2DrawHostOverlay(float windowWidth, float windowHeight, const Ps2HostPictureRect &picture)
{
    if (const Ps2HostOverlayFn overlay = ps2HostOverlaySlot().load(std::memory_order_acquire))
    {
        overlay(windowWidth, windowHeight, picture);
    }
}
