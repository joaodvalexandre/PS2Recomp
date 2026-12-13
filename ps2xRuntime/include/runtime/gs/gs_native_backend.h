#pragma once

// MKSM: the native GS backend (PS2X_GS_BACKEND=native): the primitives the frontend decodes are drawn with the host's
// OpenGL at any scale, as PCSX2's hardware renderer does (docs/research/2026-12-13-native-renderer-design.md, stage A).
// GS memory stays the CPU backend's (uploads, palettes, transfers); textures are decoded from it, render targets live
// on the GPU. Submit records on the producer's thread, Present replays the record on the window thread (raylib's GL
// context) and hands over the picture as a GL texture (PresentationFrame::gpuTexture).

#include "runtime/gs/gs_backend.h"

#include <memory>

std::unique_ptr<GSRasterBackend> CreateNativeGSBackend();

// The size in pixels of the picture filling the monitor (from the window thread, every frame): the native backend draws
// at the screen's native resolution (1x) or at twice it (2x, PS2X_GS_RESOLUTION=2 or SetPictureSettings), scaled down
// to the window when shown; one scale for both axes (the game's 4:3 picture super-sampled). PS2X_NATIVE_SCALE=<n>
// draws at n times the PS2's resolution instead.
void NativeGSSetPictureSize(uint32_t width, uint32_t height);

// The resolution the native backend's 1x stands for (display.screen_resolution): width and height, or 0 and 0 for the
// monitor's own (the default; PS2X_NATIVE_RESOLUTION=<w>x<h> at start). Any thread; read by the window loop.
void NativeGSSetResolution(uint32_t width, uint32_t height);
bool NativeGSResolution(uint32_t &width, uint32_t &height);
