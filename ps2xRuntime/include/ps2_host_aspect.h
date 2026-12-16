#pragma once

#include <algorithm>
#include <atomic>

// MKSM: where the host window shows the PS2 picture. PS2 frames do not have square pixels (a 640x448 frame is a 4:3
// picture on a TV), so the frame is shown at a display aspect, as large as the window allows and centred in it
// (letterboxed or pillarboxed). An aspect of 0 or less fills the window, whatever its shape.
struct Ps2HostPictureRect
{
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

inline Ps2HostPictureRect ps2HostPictureRect(float windowWidth, float windowHeight, float aspect)
{
    Ps2HostPictureRect rect;
    rect.width = std::max(windowWidth, 0.0f);
    rect.height = std::max(windowHeight, 0.0f);
    if (aspect <= 0.0f || rect.width <= 0.0f || rect.height <= 0.0f)
    {
        return rect;
    }
    rect.width = std::min(rect.width, rect.height * aspect);
    rect.height = rect.width / aspect;
    rect.x = (windowWidth - rect.width) * 0.5f;
    rect.y = (windowHeight - rect.height) * 0.5f;
    return rect;
}

// MKSM: the picture is scaled to the window with bilinear filtering (the default) or nearest sampling. Nearest sampling
// of a 640x256 field in a 960x720 window doubled some rows and tripled others.
inline std::atomic<bool> &ps2HostSmoothScalingSetting()
{
    static std::atomic<bool> smooth{true};
    return smooth;
}

inline bool ps2HostSmoothScaling()
{
    return ps2HostSmoothScalingSetting().load(std::memory_order_relaxed);
}

inline void ps2SetHostSmoothScaling(bool smooth)
{
    ps2HostSmoothScalingSetting().store(smooth, std::memory_order_relaxed);
}

// MKSM: what the window shows while the GS has no frame to present (no read circuit enabled, an empty display, a display
// being set up between two screens): the last picture for up to kPs2HoldMissingFrames presentations in a row, then
// black, as a TV would. Upstream filled the window with magenta, which flashed through the game's screen changes.
constexpr unsigned kPs2HoldMissingFrames = 50; // a second at 50 fields a second

inline bool ps2HostKeepsLastPicture(bool hasPicture, unsigned missedFrames)
{
    return hasPicture && missedFrames <= kPs2HoldMissingFrames;
}
