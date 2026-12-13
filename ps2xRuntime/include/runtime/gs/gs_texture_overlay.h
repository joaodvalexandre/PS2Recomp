#ifndef PS2_GS_TEXTURE_OVERLAY_H
#define PS2_GS_TEXTURE_OVERLAY_H

// MKSM: texture overlays (patch 0101): pictures painted over cells of a game texture, wherever the texture is drawn
// from (a picture of the replacement pack, or the game's own texture read from GS memory). A game registers a set of
// cells for a texture, named by its texture and palette hash as the pack names it (gs_texture_hash.h); the texture
// replacer composes the picture on its loader thread and binds it as it binds a pack picture. Used for button icons
// drawn in a game's font: the glyph cells of the icons get new pictures. A change of the sets is seen by its
// generation number; the pictures already made are composed again.
//
// Pixels are RGBA8 with the PS2's alpha (128 opaque), as the pack's pictures store it; a cell's picture is straight
// RGBA8 with alpha 0..255 and is scaled to the PS2's range.

#include "gs_texture_hash.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace GSTextureOverlay
{
    struct Cell
    {
        float u0 = 0, v0 = 0, u1 = 0, v1 = 0; // the cell in the texture, 0..1
        uint32_t width = 0, height = 0;       // its picture
        std::vector<uint8_t> rgba;            // straight RGBA8, alpha 0..255
    };

    struct Set
    {
        std::vector<Cell> cells;
    };

    using SetPtr = std::shared_ptr<const Set>;

    struct Registry
    {
        std::mutex mutex;
        std::map<std::pair<uint64_t, uint64_t>, SetPtr> sets;
        std::atomic<uint32_t> generation{0};
    };

    inline Registry &registry()
    {
        static Registry r;
        return r;
    }

    // Whether overlays are wanted (PS2X_TEXTURE_OVERLAYS=1): the texture replacer then runs without a pack too.
    inline bool wanted()
    {
        const char *v = std::getenv("PS2X_TEXTURE_OVERLAYS");
        return v && *v && std::strcmp(v, "0") != 0;
    }

    // Sets the cells of a texture (texture and palette hash); an empty or null set removes them.
    inline void set(uint64_t texHash, uint64_t clutHash, SetPtr cells)
    {
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        if (cells && !cells->cells.empty())
            r.sets[{texHash, clutHash}] = std::move(cells);
        else
            r.sets.erase({texHash, clutHash});
        r.generation.fetch_add(1, std::memory_order_release);
    }

    inline SetPtr find(uint64_t texHash, uint64_t clutHash)
    {
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        const auto it = r.sets.find({texHash, clutHash});
        return it == r.sets.end() ? nullptr : it->second;
    }

    inline uint32_t generation()
    {
        return registry().generation.load(std::memory_order_acquire);
    }

    // A picture scaled by a whole factor, bilinear, edges clamped (the game's own texture under the icons).
    inline void upscale(std::vector<uint8_t> &pixels, uint32_t &width, uint32_t &height, uint32_t factor)
    {
        if (factor <= 1 || !width || !height)
            return;
        const uint32_t w = width * factor, h = height * factor;
        std::vector<uint8_t> out(size_t(w) * h * 4);
        for (uint32_t y = 0; y < h; ++y)
        {
            const float sy = std::clamp((y + 0.5f) / factor - 0.5f, 0.0f, float(height - 1));
            const uint32_t y0 = uint32_t(sy), y1 = std::min(y0 + 1, height - 1);
            const float fy = sy - float(y0);
            for (uint32_t x = 0; x < w; ++x)
            {
                const float sx = std::clamp((x + 0.5f) / factor - 0.5f, 0.0f, float(width - 1));
                const uint32_t x0 = uint32_t(sx), x1 = std::min(x0 + 1, width - 1);
                const float fx = sx - float(x0);
                for (int c = 0; c < 4; ++c)
                {
                    auto at = [&](uint32_t xx, uint32_t yy) { return float(pixels[(size_t(yy) * width + xx) * 4 + c]); };
                    const float v = (at(x0, y0) * (1 - fx) + at(x1, y0) * fx) * (1 - fy) + (at(x0, y1) * (1 - fx) + at(x1, y1) * fx) * fy;
                    out[(size_t(y) * w + x) * 4 + c] = uint8_t(std::lround(std::clamp(v, 0.0f, 255.0f)));
                }
            }
        }
        pixels.swap(out);
        width = w;
        height = h;
    }

    // Paints the cells over a picture: each cell is cleared, and its picture drawn in it scaled to fit (aspect kept,
    // centred), sampled bilinear with premultiplied alpha (no dark fringes), alpha scaled to the PS2's 0..128.
    inline void compose(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, const Set &set)
    {
        if (pixels.size() < size_t(width) * height * 4)
            return;
        for (const Cell &cell : set.cells)
        {
            const int x0 = std::clamp(int(std::lround(cell.u0 * width)), 0, int(width));
            const int x1 = std::clamp(int(std::lround(cell.u1 * width)), 0, int(width));
            const int y0 = std::clamp(int(std::lround(cell.v0 * height)), 0, int(height));
            const int y1 = std::clamp(int(std::lround(cell.v1 * height)), 0, int(height));
            if (x1 <= x0 || y1 <= y0)
                continue;
            for (int y = y0; y < y1; ++y)
                std::memset(&pixels[(size_t(y) * width + x0) * 4], 0, size_t(x1 - x0) * 4);
            if (!cell.width || !cell.height || cell.rgba.size() < size_t(cell.width) * cell.height * 4)
                continue;
            const float scale = std::min(float(x1 - x0) / cell.width, float(y1 - y0) / cell.height);
            const float dw = cell.width * scale, dh = cell.height * scale;
            const float ox = x0 + (float(x1 - x0) - dw) * 0.5f, oy = y0 + (float(y1 - y0) - dh) * 0.5f;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x)
                {
                    // the picture's texel under this pixel's centre
                    const float sx = (x + 0.5f - ox) / scale - 0.5f, sy = (y + 0.5f - oy) / scale - 0.5f;
                    if (sx < -0.5f || sy < -0.5f || sx > cell.width - 0.5f || sy > cell.height - 0.5f)
                        continue;
                    const float cx = std::clamp(sx, 0.0f, float(cell.width - 1)), cy = std::clamp(sy, 0.0f, float(cell.height - 1));
                    const uint32_t ix = uint32_t(cx), iy = uint32_t(cy);
                    const uint32_t jx = std::min(ix + 1, cell.width - 1), jy = std::min(iy + 1, cell.height - 1);
                    const float fx = cx - float(ix), fy = cy - float(iy);
                    float acc[4] = {};
                    const struct { uint32_t x, y; float w; } taps[4] = {
                        {ix, iy, (1 - fx) * (1 - fy)}, {jx, iy, fx * (1 - fy)}, {ix, jy, (1 - fx) * fy}, {jx, jy, fx * fy}};
                    for (const auto &t : taps)
                    {
                        const uint8_t *p = &cell.rgba[(size_t(t.y) * cell.width + t.x) * 4];
                        const float a = p[3] / 255.0f * t.w;
                        acc[0] += p[0] * a;
                        acc[1] += p[1] * a;
                        acc[2] += p[2] * a;
                        acc[3] += a;
                    }
                    uint8_t *d = &pixels[(size_t(y) * width + x) * 4];
                    if (acc[3] <= 0.0f)
                        continue;
                    for (int c = 0; c < 3; ++c)
                        d[c] = uint8_t(std::lround(std::clamp(acc[c] / acc[3], 0.0f, 255.0f)));
                    d[3] = uint8_t(std::lround(std::clamp(acc[3], 0.0f, 1.0f) * 128.0f));
                }
        }
    }

    // The game's own texture as RGBA8 (PS2 alpha) from GS memory: TEX0, TEXA and the TEX0 of the last palette load,
    // as the texture replacer gets them (GSTextureReplace::Created). False for a format it does not read.
    inline bool decodeBase(const uint8_t *vram, uint64_t tex0, uint64_t texa, uint64_t clutTex0, std::vector<uint8_t> &out,
                           uint32_t &width, uint32_t &height)
    {
        using namespace GSTextureHash;
        const Tex0 t = Tex0::decode(tex0);
        const Texa a = Texa::decode(texa);
        Layout l;
        if (!handled(t.psm) || !layoutOf(t.psm, l) || t.tw > 10 || t.th > 10)
            return false;
        std::vector<uint32_t> palette;
        if (isPalette(t.psm) && !paletteFull(vram, Tex0::decode(clutTex0), t, a, Texclut(), palette))
            return false;
        width = 1u << t.tw;
        height = 1u << t.th;
        out.assign(size_t(width) * height * 4, 0);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                uint32_t v = readTexel(vram, l, t, a, x, y);
                if (isPalette(t.psm))
                    v = v < palette.size() ? palette[v] : 0u;
                uint8_t *d = &out[(size_t(y) * width + x) * 4];
                d[0] = uint8_t(v);
                d[1] = uint8_t(v >> 8);
                d[2] = uint8_t(v >> 16);
                d[3] = uint8_t(v >> 24);
            }
        return true;
    }
}

#endif
