#pragma once

// MKSM: the rules of the native GS backend (gs_native_backend.cpp) that need no GPU, kept apart so that the tests check
// them: the GS blend equation as fixed-function blending, the pages a rectangle of GS memory covers, the displayed
// rectangle of a circuit.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace GSNative
{
    // The GS blend: Cv = (A - B) * C + D, A, B and D one of Cs, Cd, 0 and C one of As, Ad, FIX (ALPHA_1/2).
    // As fixed-function blending: Cv = Cs * Fs (+ or -) Cd * Fd.
    enum class Factor : uint8_t
    {
        Zero,
        One,
        C,          // the C of the equation: As, Ad or FIX
        OneMinusC,
    };
    enum class Equation : uint8_t
    {
        Add,             // Cs * Fs + Cd * Fd
        Subtract,        // Cs * Fs - Cd * Fd
        ReverseSubtract, // Cd * Fd - Cs * Fs
    };
    enum class Source : uint8_t
    {
        As,
        Ad,
        Fix,
    };
    struct Blend
    {
        Factor src = Factor::One;
        Factor dst = Factor::Zero;
        Equation equation = Equation::Add;
        Source c = Source::As;
        uint8_t fix = 0;
        bool exact = true; // false: an equation fixed-function blending cannot make (1 + C), approximated
    };

    inline Blend blendOf(uint64_t alpha)
    {
        const uint32_t a = alpha & 3u, b = (alpha >> 2) & 3u, c = (alpha >> 4) & 3u, d = (alpha >> 6) & 3u;
        Blend out{};
        out.c = c == 0u ? Source::As : c == 1u ? Source::Ad : Source::Fix;
        out.fix = static_cast<uint8_t>((alpha >> 32) & 0xFFu);
        // the coefficient of Cs and of Cd as k1 * C + k0
        auto coefficient = [&](uint32_t which, int &k1, int &k0)
        {
            k1 = (a == which ? 1 : 0) - (b == which ? 1 : 0);
            k0 = d == which ? 1 : 0;
        };
        int s1 = 0, s0 = 0, d1 = 0, d0 = 0;
        coefficient(0u, s1, s0);
        coefficient(1u, d1, d0);
        // a positive factor (k1 * C + k0 >= 0 for every C in [0, 1]), or the negative -C
        auto positive = [&](int k1, int k0, Factor &f) -> bool
        {
            if (k1 == 0 && k0 == 0) { f = Factor::Zero; return true; }
            if (k1 == 0 && k0 == 1) { f = Factor::One; return true; }
            if (k1 == 1 && k0 == 0) { f = Factor::C; return true; }
            if (k1 == -1 && k0 == 1) { f = Factor::OneMinusC; return true; }
            if (k1 == 1 && k0 == 1) { f = Factor::One; out.exact = false; return true; } // 1 + C
            return false; // -C
        };
        Factor fs{}, fd{};
        const bool srcPositive = positive(s1, s0, fs);
        const bool dstPositive = positive(d1, d0, fd);
        if (srcPositive && dstPositive)
        {
            out.src = fs;
            out.dst = fd;
            out.equation = Equation::Add;
        }
        else if (!srcPositive && dstPositive)
        {
            out.src = Factor::C; // Cd * Fd - Cs * C
            out.dst = fd;
            out.equation = Equation::ReverseSubtract;
        }
        else if (srcPositive && !dstPositive)
        {
            out.src = fs; // Cs * Fs - Cd * C
            out.dst = Factor::C;
            out.equation = Equation::Subtract;
        }
        else
        {
            out.src = Factor::Zero; // -Cs * C - Cd * C: below 0, clamped
            out.dst = Factor::Zero;
            out.equation = Equation::Add;
        }
        return out;
    }

    // MKSM: which input the fixed-function blend takes a factor from. The source alpha the blend uses is the second
    // output of the fragment shader (dual-source blending: the alpha before FBA changes the one written), the
    // destination alpha is the target's own, and FIX is the blend constant.
    enum class BlendInput : uint8_t
    {
        Zero,
        One,
        Src1Alpha,
        DstAlpha,
        ConstantAlpha,
        OneMinusSrc1Alpha,
        OneMinusDstAlpha,
        OneMinusConstantAlpha,
    };

    inline BlendInput blendInput(Factor f, Source c)
    {
        switch (f)
        {
        case Factor::Zero:
            return BlendInput::Zero;
        case Factor::One:
            return BlendInput::One;
        case Factor::C:
            return c == Source::As ? BlendInput::Src1Alpha : c == Source::Ad ? BlendInput::DstAlpha
                                                                              : BlendInput::ConstantAlpha;
        case Factor::OneMinusC:
            return c == Source::As   ? BlendInput::OneMinusSrc1Alpha
                   : c == Source::Ad ? BlendInput::OneMinusDstAlpha
                                     : BlendInput::OneMinusConstantAlpha;
        }
        return BlendInput::One;
    }

    // The target keeps the alpha as value / 128 in an 8-bit channel (128 and up, the GS's bit 7, is 255, as the
    // channel saturates at 1.0). The destination alpha test (DATE) reads bit 7 back from that: a stored value above
    // 254 (the shader's `a * 255 > 254`).
    inline uint8_t storedAlpha(uint32_t alpha)
    {
        const uint32_t scaled = (std::min<uint32_t>(alpha, 255u) * 255u + 64u) / 128u; // rounded, as the GPU does
        return static_cast<uint8_t>(std::min<uint32_t>(scaled, 255u));
    }

    inline bool dateBit7(uint8_t stored)
    {
        return stored > 254u;
    }

    // MKSM 0122: the anisotropic filtering asked for (PS2X_NATIVE_ANISOTROPY): 2, 4, 8 or 16; anything else is off (1)
    inline float anisotropyOf(const char *value)
    {
        if (!value)
            return 1.0f;
        for (const char *level : {"2", "4", "8", "16"})
            if (std::strcmp(value, level) == 0)
                return float(std::atoi(level));
        return 1.0f;
    }

    // MKSM 0121: CLAMP's region modes along one axis (WMS or WMT), on a coordinate in texels: region clamp (2) keeps it
    // within the texels MIN..MAX, half a texel inside their edges so that bilinear filtering reads none outside; region
    // repeat (3) makes the texel (texel & MIN) | MAX, the position within it kept. Repeat (0) and clamp (1) are the
    // sampler's. The fragment shader does the same.
    inline float regionCoord(uint32_t mode, float coord, uint32_t minimum, uint32_t maximum)
    {
        if (mode == 2u)
            return std::min(std::max(coord, float(minimum) + 0.5f), float(maximum) + 0.5f);
        if (mode == 3u)
        {
            const float texel = std::floor(coord);
            const int32_t wrapped = (int32_t(texel) & int32_t(minimum)) | int32_t(maximum);
            return float(wrapped) + (coord - texel);
        }
        return coord;
    }

    // The field a buffer's pictures are for: each new picture shown votes with the field it was first shown on; the
    // majority wins (a tie is field 0), and the counts are halved above 4096 so that a change of rhythm is followed.
    struct FieldVote
    {
        uint32_t votes[2] = {0, 0};
        uint32_t parity = 0;

        uint32_t vote(uint32_t field)
        {
            if (++votes[field & 1u] > 4096u)
            {
                votes[0] /= 2u;
                votes[1] /= 2u;
            }
            parity = votes[1] > votes[0] ? 1u : 0u;
            return parity;
        }
    };

    // The size of a page (8 KB) of a pixel format, in pixels.
    inline void pageSize(uint32_t psm, uint32_t &width, uint32_t &height)
    {
        switch (psm)
        {
        case 0x02: case 0x0A: case 0x32: case 0x3A: // CT16, CT16S, Z16, Z16S
            width = 64; height = 64; return;
        case 0x13: // T8
            width = 128; height = 64; return;
        case 0x14: // T4
            width = 128; height = 128; return;
        default: // CT32, CT24, Z32, Z24, T8H, T4HL, T4HH (the 32-bit layout)
            width = 64; height = 32; return;
        }
    }

    constexpr uint32_t kPages = 512; // 4 MB of GS memory

    // The pages a rectangle of a buffer covers (block base `bp`, width `bw` in 64 pixels), appended to `out`, each once.
    inline void pagesOfRect(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                            std::vector<uint32_t> &out)
    {
        if (w == 0u || h == 0u)
            return;
        uint32_t pw = 64, ph = 32;
        pageSize(psm, pw, ph);
        const uint32_t perRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u) / pw);
        const uint32_t base = bp >> 5u;
        const uint32_t spill = (bp & 31u) != 0u ? 1u : 0u; // a base inside a page reaches into the next
        const uint32_t col0 = x / pw, col1 = (x + w - 1u) / pw;
        const uint32_t row0 = y / ph, row1 = (y + h - 1u) / ph;
        const size_t first = out.size();
        for (uint32_t row = row0; row <= row1; ++row)
            for (uint32_t col = col0; col <= col1 + spill; ++col)
            {
                const uint32_t page = (base + row * perRow + col) % kPages;
                if (std::find(out.begin() + static_cast<std::ptrdiff_t>(first), out.end(), page) == out.end())
                    out.push_back(page);
            }
    }

    // The rectangle a read circuit shows: DISPFB (buffer, read origin) and DISPLAY (size), SMODE2 for the field buffers.
    struct DisplayRect
    {
        uint32_t fbp = 0, fbw = 0, psm = 0;
        uint32_t x = 0, y = 0, width = 0, height = 0;
        bool fieldBuffer = false; // interlaced, FFMD: each field is a buffer of its own, half the lines
    };

    inline DisplayRect displayRect(uint64_t dispfb, uint64_t display, uint64_t smode2)
    {
        DisplayRect r{};
        r.fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
        r.fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
        r.psm = static_cast<uint32_t>((dispfb >> 15) & 0x1Fu);
        r.x = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
        r.y = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
        const uint32_t dw = static_cast<uint32_t>((display >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0x0Fu);
        r.width = (dw + 1u) / (magh + 1u);
        r.height = dh + 1u;
        r.fieldBuffer = (smode2 & 3u) == 3u;
        if (r.fieldBuffer)
            r.height = (r.height + 1u) / 2u;
        if (r.width < 64u || r.height < 64u)
        {
            r.width = 640u;
            r.height = r.fieldBuffer ? 224u : 448u;
        }
        r.width = std::min<uint32_t>(r.width, 1024u);
        r.height = std::min<uint32_t>(r.height, 1024u);
        return r;
    }

    // The GS texture functions on 0-255 values (the shader does the same in floats): MODULATE, DECAL, HIGHLIGHT,
    // HIGHLIGHT2; rgba in and out, `tcc` whether the texture's alpha is used.
    inline void textureFunction(uint32_t tfx, bool tcc, const uint32_t f[4], const uint32_t t[4], uint32_t out[4])
    {
        auto clamp = [](uint32_t v) { return std::min<uint32_t>(v, 255u); };
        for (int i = 0; i < 3; ++i)
            out[i] = tfx == 1u ? t[i] : tfx == 0u ? clamp((f[i] * t[i]) >> 7) : clamp(((f[i] * t[i]) >> 7) + f[3]);
        if (!tcc)
            out[3] = f[3];
        else if (tfx == 0u)
            out[3] = clamp((f[3] * t[3]) >> 7);
        else if (tfx == 2u)
            out[3] = clamp(t[3] + f[3]);
        else
            out[3] = t[3];
    }
}
