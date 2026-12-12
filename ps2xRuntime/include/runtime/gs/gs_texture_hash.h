#ifndef PS2_GS_TEXTURE_HASH_H
#define PS2_GS_TEXTURE_HASH_H

// MKSM: the names PCSX2 gives a GS texture in a texture replacement pack (GSTextureReplacements), computed from a copy
// of GS memory: <texture hash>-<palette hash>-<bits> for palette textures, <texture hash>-<bits> for the others, with
// "-r<W>x<H>" before the bits for a texture read through a clamp region, and "-mip<N>" after them for a mipmap level.
// The texture hash is XXH3-64 over GS memory as PCSX2's HashTextureLevel reads it (GSTextureCache.cpp): the raw
// 256-byte blocks of the texture in block-row order, or, when the texture is smaller than one block, has a region that
// does not start at the top left, or is in a format whose texels do not fill 32 bits (CT24, CT16, CT16S), its texels
// expanded to what the GPU would see (palette indices one byte each, colours four bytes, 16 and 24-bit colours with
// the alpha of TEXA), row by row. A mipmapped texture's hash goes on over the next levels (HashCacheKey::Create).
// The palette hash is XXH3-64 over the 16 or 256 32-bit entries of the loaded palette (GSClut::Read32); the bits are
// PSM, TW and TH, and for the 16 and 24-bit colour formats TA0, AEM and TA1 of TEXA (HashCacheKey::Create).
// Handled: textures CT32, CT24, CT16, CT16S, T8, T4; palettes CT32, CT24, CT16, CT16S in CSM1 and CSM2. Not handled:
// the textures in the high-byte formats (T8H, T4HL, T4HH) and the Z formats. The names also depend on PCSX2's settings
// (hardware mipmapping decides whether the mip levels are hashed at all); see
// docs/research/2026-12-12-texture-names-more.md.

#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#define XXH_INLINE_ALL
#include <xxhash.h>

namespace GSTextureHash
{
    inline constexpr uint32_t kVramSize = 4u * 1024u * 1024u;
    inline constexpr uint32_t kBlocks = kVramSize / 256u;

    inline constexpr uint32_t PSM_CT32 = 0x00, PSM_CT24 = 0x01, PSM_CT16 = 0x02, PSM_CT16S = 0x0A, PSM_T8 = 0x13,
                              PSM_T4 = 0x14;

    struct Tex0
    {
        uint32_t tbp0, tbw, psm, tw, th, cbp, cpsm, csm, csa, cld;
        static Tex0 decode(uint64_t v)
        {
            return {uint32_t(v & 0x3fff), uint32_t((v >> 14) & 0x3f), uint32_t((v >> 20) & 0x3f),
                    uint32_t((v >> 26) & 0xf), uint32_t((v >> 30) & 0xf), uint32_t((v >> 37) & 0x3fff),
                    uint32_t((v >> 51) & 0xf), uint32_t((v >> 55) & 1), uint32_t((v >> 56) & 0x1f),
                    uint32_t((v >> 61) & 7)};
        }
    };

    // TEXA: the alpha of the 16 and 24-bit colour formats (TA0 for a clear alpha bit and for CT24, TA1 for a set one,
    // AEM: a colour of 0 is transparent).
    struct Texa
    {
        uint32_t ta0 = 0, aem = 0, ta1 = 0;
        static Texa decode(uint64_t v)
        {
            return {uint32_t(v & 0xff), uint32_t((v >> 15) & 1), uint32_t((v >> 32) & 0xff)};
        }
    };

    // TEXCLUT: where a CSM2 palette is read from (a row of a CT32/CT16 picture).
    struct Texclut
    {
        uint32_t cbw = 0, cou = 0, cov = 0;
        static Texclut decode(uint64_t v)
        {
            return {uint32_t(v & 0x3f), uint32_t((v >> 6) & 0x3f), uint32_t((v >> 12) & 0x3ff)};
        }
    };

    // The area of a texture that is read (GSTextureCache::SourceRegion): the texels min..max of a clamp region, or all
    // zero for the whole texture. Mirrors PCSX2's, including that a region is "there" when either of its two bounds of
    // an axis is not 0.
    struct Region
    {
        int32_t minx = 0, maxx = 0, miny = 0, maxy = 0;
        bool hasX() const { return minx != 0 || maxx != 0; }
        bool hasY() const { return miny != 0 || maxy != 0; }
        int32_t width() const { return maxx - minx; }
        int32_t height() const { return maxy - miny; }

        // The region of the texels GetRect gives for a texture of tw x th: {left, top, right, bottom}.
        void rect(int32_t tw, int32_t th, int32_t out[4]) const
        {
            out[0] = hasX() ? minx : 0;
            out[1] = hasY() ? miny : 0;
            out[2] = hasX() ? maxx : tw;
            out[3] = hasY() ? maxy : th;
        }

        // SourceRegion::AdjustForMipmap: the region at a smaller level (at least one texel).
        Region adjustForMipmap(uint32_t level) const
        {
            Region r;
            if (hasX())
            {
                r.minx = minx >> level;
                r.maxx = r.minx + std::max(width() >> level, 1);
            }
            if (hasY())
            {
                r.miny = miny >> level;
                r.maxy = r.miny + std::max(height() >> level, 1);
            }
            return r;
        }

        // SourceRegion::Create: the region PCSX2 gives a texture from the CLAMP register (WMS/WMT 2 is "region clamp", 3
        // "region repeat"). For a mipmap level PCSX2 passes CLAMP with MINU/MAXU/MINV/MAXV already shifted right by the
        // level of the first one used.
        // Only the CLAMP side of PCSX2's regions. PCSX2's CreateSource also cuts a plainly clamped texture down to a
        // recent upload (the last 10 draws, same DBP/DBW/DPSM) and the draw's page-aligned UV range: such a texture is
        // named <hash>-r<W>x<H>-<bits> there and is not modelled here (it needs the upload list and the draw's UVs).
        static Region fromClamp(const Tex0 &t, uint64_t clamp)
        {
            const uint32_t wms = clamp & 3, wmt = (clamp >> 2) & 3;
            const uint32_t minu = (clamp >> 4) & 0x3ff, maxu = (clamp >> 14) & 0x3ff;
            const uint32_t minv = (clamp >> 24) & 0x3ff, maxv = (clamp >> 34) & 0x3ff;
            Region r;
            const uint32_t w = 1u << t.tw, h = 1u << t.th;
            if (wms == 2 && maxu >= minu)
            {
                const uint32_t rw = maxu - minu + 1;
                if (rw < w || maxu >= w)
                {
                    r.minx = int32_t(minu);
                    r.maxx = int32_t(maxu + 1);
                }
            }
            else if (wms == 3 && minu != 0)
            {
                const uint32_t rw = ((minu | maxu) - maxu) + 1;
                if (rw < w || (maxu != 0 && rw <= w))
                {
                    r.minx = int32_t(maxu);
                    r.maxx = int32_t((minu | maxu) + 1);
                }
            }
            if (wmt == 2 && maxv >= minv)
            {
                const uint32_t rh = maxv - minv + 1;
                if (rh < h || maxv >= h)
                {
                    r.miny = int32_t(minv);
                    r.maxy = int32_t(maxv + 1);
                }
            }
            else if (wmt == 3 && minv != 0)
            {
                const uint32_t rh = ((minv | maxv) - maxv) + 1;
                if (rh < h || (maxv != 0 && rh <= h))
                {
                    r.miny = int32_t(maxv);
                    r.maxy = int32_t((minv | maxv) + 1);
                }
            }
            return r;
        }
    };

    // GSState::GetTex0Layer: the TEX0 of a mipmap level (1 to 6) from MIPTBP1 (levels 1-3) and MIPTBP2 (4-6): its
    // own base pointer and width, and TW and TH reduced by the level (never below 0). Level 0 is the TEX0 itself.
    inline Tex0 mipLevelTex0(Tex0 base, uint64_t miptbp1, uint64_t miptbp2, uint32_t level)
    {
        if (level == 0)
            return base;
        const uint64_t reg = level <= 3 ? miptbp1 : miptbp2;
        const uint32_t k = (level - 1) % 3;
        base.tbp0 = uint32_t((reg >> (20 * k)) & 0x3fff);
        base.tbw = uint32_t((reg >> (20 * k + 14)) & 0x3f);
        base.tw = base.tw <= level ? 0 : base.tw - level;
        base.th = base.th <= level ? 0 : base.th - level;
        return base;
    }

    // The block layout of a format, as PCSX2's GSSwizzleInfo: page and block sizes (log2, in texels) and the order of
    // the 32 blocks of a page.
    struct Layout
    {
        uint32_t pageShiftX, pageShiftY, blockShiftX, blockShiftY;
        const uint8_t *blockTable; // [rows][columns], blocks
        uint32_t columns, rows;
    };

    inline bool layoutOf(uint32_t psm, Layout &out)
    {
        switch (psm)
        {
        case PSM_CT32:
        case PSM_CT24:
            out = {6, 5, 3, 3, &GSPSMCT32::blockTable32[0][0], 8, 4};
            return true;
        case PSM_CT16:
            out = {6, 6, 4, 3, &GSPSMCT16::blockTable16[0][0], 4, 8};
            return true;
        case PSM_CT16S:
            out = {6, 6, 4, 3, &GSPSMCT16::blockTable16S[0][0], 4, 8};
            return true;
        case PSM_T8:
            out = {7, 6, 4, 4, &GSPSMT8::blockTable8[0][0], 8, 4};
            return true;
        case PSM_T4:
            out = {7, 7, 5, 4, &GSPSMT4::blockTable4[0][0], 4, 8};
            return true;
        }
        return false;
    }

    // PCSX2's GSOffset::BNHelper(off, x, y).value(): the block holding texel (x, y). The buffer width counts pages of
    // the format (TBW is in 64-texel units; for T8 and T4, whose pages are 128 wide, half of it).
    inline uint32_t blockNumber(const Layout &l, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        const uint32_t bwPages = bw >> (l.pageShiftX - 6);
        const uint32_t base = bp + ((y >> l.pageShiftY) * bwPages + (x >> l.pageShiftX)) * 32u;
        const uint32_t bx = (x >> l.blockShiftX) & (l.columns - 1), by = (y >> l.blockShiftY) & (l.rows - 1);
        return (base + l.blockTable[by * l.columns + bx]) % kBlocks;
    }

    // The byte offset of texel (x, y) of a CT32 (or CT24) buffer.
    inline uint32_t addressCT32(const Layout &l, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        return blockNumber(l, bp, bw, x, y) * 256u + uint32_t(GSPSMCT32::columnTable32[y & 7][x & 7]) * 4u;
    }

    // The byte offset of texel (x, y) of a CT16 or CT16S buffer: the block, the column of 16x2 texels (64 bytes), the
    // texel in the column.
    inline uint32_t addressCT16(const Layout &l, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        return blockNumber(l, bp, bw, x, y) * 256u + ((y >> 1) & 3u) * 64u +
               uint32_t(GSPSMCT16::columnTable16[y & 1][x & 15]) * 2u;
    }

    inline uint8_t readIndex(const uint8_t *vram, const Layout &l, const Tex0 &t, uint32_t x, uint32_t y)
    {
        const uint32_t block = blockNumber(l, t.tbp0, t.tbw, x, y) * 256u;
        if (t.psm == PSM_T8)
            return vram[block + GSPSMT8::columnTable8[y & 15][x & 15]];
        const uint32_t nibble = GSPSMT4::columnTable4[y & 15][x & 31];
        const uint8_t byte = vram[block + nibble / 2];
        return (nibble & 1) ? uint8_t(byte >> 4) : uint8_t(byte & 15);
    }

    inline bool isPalette(uint32_t psm) { return psm == PSM_T8 || psm == PSM_T4; }
    inline bool handled(uint32_t psm)
    {
        return psm == PSM_CT32 || psm == PSM_CT24 || psm == PSM_CT16 || psm == PSM_CT16S || isPalette(psm);
    }
    // Whether the name carries TEXA (psm.pal == 0 && psm.fmt > 0: the 24 and 16-bit colour formats).
    inline bool usesTexa(uint32_t psm) { return psm == PSM_CT24 || psm == PSM_CT16 || psm == PSM_CT16S; }
    // psm.fmsk: the bits of a 32-bit pixel the format covers; a texture is hashed from raw blocks only when it is all.
    inline uint32_t formatMask(uint32_t psm)
    {
        switch (psm)
        {
        case PSM_CT24: return 0x00FFFFFFu;
        case PSM_CT16:
        case PSM_CT16S: return 0x80F8F8F8u;
        }
        return 0xFFFFFFFFu;
    }

    // Expand16to32 / GSClut::Expand16: a 16-bit colour as RGBA8888 (5 bits to the top of each byte, not replicated)
    // with the alpha of TEXA: TA1 when bit 15 is set, else TA0, and 0 for the colour 0 when AEM is set.
    inline uint32_t expand16(uint32_t c, const Texa &a)
    {
        c &= 0xffff;
        const uint32_t rgb = ((c << 3) & 0xf8u) | ((c << 6) & 0xf800u) | ((c << 9) & 0xf80000u);
        uint32_t alpha = (c & 0x8000u) ? a.ta1 : a.ta0;
        if (a.aem && c == 0)
            alpha = 0;
        return rgb | alpha << 24;
    }

    // Expand24to32: the 24-bit colour with TA0 as alpha (0 for the colour 0 when AEM is set).
    inline uint32_t expand24(uint32_t c, const Texa &a)
    {
        c &= 0x00ffffffu;
        return c | ((a.aem && c == 0) ? 0u : a.ta0 << 24);
    }

    // A texel of a texture as the GPU gets it: the index for a palette format, else RGBA8888.
    inline uint32_t readTexel(const uint8_t *vram, const Layout &l, const Tex0 &t, const Texa &a, uint32_t x, uint32_t y)
    {
        auto word = [&](uint32_t at) { return uint32_t(vram[at]) | uint32_t(vram[at + 1]) << 8 | uint32_t(vram[at + 2]) << 16 | uint32_t(vram[at + 3]) << 24; };
        switch (t.psm)
        {
        case PSM_CT32: return word(addressCT32(l, t.tbp0, t.tbw, x, y));
        case PSM_CT24: return expand24(word(addressCT32(l, t.tbp0, t.tbw, x, y)), a);
        case PSM_CT16:
        case PSM_CT16S:
        {
            const uint32_t at = addressCT16(l, t.tbp0, t.tbw, x, y);
            return expand16(uint32_t(vram[at]) | uint32_t(vram[at + 1]) << 8, a);
        }
        }
        return readIndex(vram, l, t, x, y);
    }

    // HashTextureLevel: feeds one level of a texture into a running hash.
    inline void hashLevel(XXH3_state_t &state, const uint8_t *vram, const Tex0 &t, const Texa &texa, const Region &region)
    {
        Layout l{};
        if (!handled(t.psm) || !layoutOf(t.psm, l))
            return;
        const int32_t bsx = 1 << l.blockShiftX, bsy = 1 << l.blockShiftY;
        const int32_t tw = region.hasX() ? region.width() : (1 << t.tw);
        const int32_t th = region.hasY() ? region.height() : (1 << t.th);
        int32_t rect[4];
        region.rect(tw, th, rect);
        // the block-aligned outside of the rectangle
        const int32_t left = rect[0] & ~(bsx - 1), top = rect[1] & ~(bsy - 1);
        const int32_t right = (rect[2] + bsx - 1) & ~(bsx - 1), bottom = (rect[3] + bsy - 1) & ~(bsy - 1);
        if (tw < bsx || th < bsy || formatMask(t.psm) != 0xFFFFFFFFu || region.maxx > 0 || region.miny > 0)
        {
            // The texels, row by row (PCSX2 skips the block padding, which can hold anything). PCSX2 expands the
            // block-aligned row and starts each hashed row (rect.left - block_rect.left) BYTES in, not texels: for
            // the 4-byte formats a region whose left edge is not block-aligned starts inside a texel. Same here.
            const bool palette = isPalette(t.psm);
            const size_t bpt = palette ? 1 : 4;
            const size_t offset = size_t(rect[0] - left), length = size_t(tw) * bpt;
            std::vector<uint8_t> row(std::max(size_t(right - left) * bpt, offset + length), 0);
            for (int32_t y = 0; y < th; ++y)
            {
                for (int32_t x = left; x < right; ++x)
                {
                    const uint32_t v = readTexel(vram, l, t, texa, uint32_t(x), uint32_t(rect[1] + y));
                    const size_t at = size_t(x - left) * bpt;
                    if (palette)
                        row[at] = uint8_t(v);
                    else
                        for (int b = 0; b < 4; ++b)
                            row[at + size_t(b)] = uint8_t(v >> (8 * b));
                }
                XXH3_64bits_update(&state, row.data() + offset, length);
            }
        }
        else
        {
            for (int32_t by = top >> l.blockShiftY; by < (bottom >> l.blockShiftY); ++by)
                for (int32_t bx = left >> l.blockShiftX; bx < (right >> l.blockShiftX); ++bx)
                    XXH3_64bits_update(&state, vram + blockNumber(l, t.tbp0, t.tbw, uint32_t(bx) << l.blockShiftX,
                                                                  uint32_t(by) << l.blockShiftY) * 256u, 256);
        }
    }

    // The texture hash of the whole texture (no region, base level only; TEXA only matters for CT24 and CT16).
    inline uint64_t textureHash(const uint8_t *vram, const Tex0 &t, const Texa &texa = Texa(), const Region &region = Region())
    {
        if (!handled(t.psm))
            return 0;
        XXH3_state_t state;
        XXH3_64bits_reset(&state);
        hashLevel(state, vram, t, texa, region);
        return XXH3_64bits_digest(&state);
    }

    // HashCacheKey::Create with mipmaps: the base level, then each of the other levels with the region reduced for it
    // (`levels[0]` is the base level's TEX0, `levels[i]` the TEX0 of level i, see mipLevelTex0). PCSX2 passes the
    // levels only when its hardware mipmapping is on (and the draw uses mipmaps); otherwise the base level alone is
    // hashed, which is textureHash.
    inline uint64_t textureHashMips(const uint8_t *vram, const Tex0 *levels, size_t count, const Texa &texa,
                                    const Region &region)
    {
        if (count == 0 || !handled(levels[0].psm))
            return 0;
        XXH3_state_t state;
        XXH3_64bits_reset(&state);
        hashLevel(state, vram, levels[0], texa, region);
        for (size_t i = 1; i < count; ++i)
            hashLevel(state, vram, levels[i], texa, region.adjustForMipmap(uint32_t(i)));
        return XXH3_64bits_digest(&state);
    }

    // The palette as GSClut::Read32 makes it for a CT32/CT24 palette in CSM1, loaded from `clut` (the TEX0 that loaded
    // it: CBP) and read with the texture's TEX0 (PSM, CSA). T8: 256 entries stored as a 16x16 CT32 picture with bits 3
    // and 4 of the index swapped; a CSA above 0 moves the 16-entry groups, the last group repeating. T4: 16 entries, an
    // 8x2 picture. Returns false for the other palette formats.
    inline bool palette(const uint8_t *vram, const Tex0 &clut, const Tex0 &t, std::vector<uint32_t> &out)
    {
        if ((clut.cpsm != PSM_CT32 && clut.cpsm != PSM_CT24) || clut.csm != 0 || !isPalette(t.psm))
            return false;
        Layout l{};
        layoutOf(PSM_CT32, l);
        auto entry = [&](uint32_t x, uint32_t y) {
            const uint8_t *p = vram + addressCT32(l, clut.cbp, 1, x, y);
            return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
        };
        if (t.psm == PSM_T4)
        {
            out.resize(16);
            for (uint32_t i = 0; i < 16; ++i)
                out[i] = entry(i & 7, i >> 3);
            return true;
        }
        out.resize(256);
        const uint32_t csa = t.csa & 15;
        for (uint32_t j = 0; j < 256; ++j)
        {
            const uint32_t i = std::min(j / 16 + csa, 15u) * 16 + (j & 15);
            const uint32_t p = (i & 0xE7u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
            out[j] = entry(p & 15, p >> 4);
        }
        return true;
    }

    // The palette for every colour format and both CSMs: PCSX2's CLUT memory (m_clut, 16-bit halves) written as the
    // loader's TEX0 and TEXCLUT say and read as the texture's TEX0 and TEXA say. The load and the texture are assumed
    // to be one TEX0 (as when a game loads the palette with the texture's own TEX0: CLD), so a CSA that differs between
    // them, or a read of entries that were never written, returns false (PCSX2 would read the palette of an earlier
    // load there). CSM1 CT32/CT24 is the function above.
    //   CT32/CT24, CSM2: entry i of the load is the word at (COU * 16 + i, COV) of a CT32 picture of width CBW at CBP,
    //   stored at group CSA & 15 of the lo/hi arrays (WriteCLUT32_CSM2); T8 reads group g from min(g + CSA & 15, 15).
    //   CT16/CT16S, CSM1: 256 (T8) or 16 (T4) entries from the 512 or 32 bytes at CBP, in GSClut's table order
    //   (clutTableT16I8, clutTableT16I4: a 32-entry pattern, repeated for each 32 entries), read from CSA << 4.
    //   CT16/CT16S, CSM2: the halfwords at (COU * 16 + i, COV) of a CT16 (CT16S) picture of width CBW at CBP.
    // 16-bit entries are expanded with TEXA (Expand16).
    inline bool paletteFull(const uint8_t *vram, const Tex0 &clut, const Tex0 &t, const Texa &texa,
                            const Texclut &texclut, std::vector<uint32_t> &out)
    {
        if (!isPalette(t.psm))
            return false;
        const bool csm2 = clut.csm != 0;
        if (clut.cpsm == PSM_CT32 || clut.cpsm == PSM_CT24)
        {
            if (!csm2)
                return palette(vram, clut, t, out);
            // CSM2, 32 bits: the lo halves at [0, 256), the hi halves 256 above, from the loader's CSA group
            Layout l{};
            layoutOf(PSM_CT32, l);
            const uint32_t n = t.psm == PSM_T4 ? 16 : 256;
            std::vector<uint16_t> mem(1024, 0);
            std::vector<uint8_t> written(1024, 0);
            const uint32_t base = (clut.csa & 15) * 16;
            for (uint32_t i = 0; i < n; ++i)
            {
                const uint8_t *p = vram + addressCT32(l, clut.cbp, texclut.cbw, texclut.cou * 16 + i, texclut.cov);
                mem[base + i] = uint16_t(p[0] | p[1] << 8);
                mem[base + i + 256] = uint16_t(p[2] | p[3] << 8);
                written[base + i] = written[base + i + 256] = 1;
            }
            out.assign(n, 0);
            const uint32_t csaT = t.csa & 15;
            for (uint32_t g = 0; g < n / 16; ++g)
            {
                const uint32_t from = t.psm == PSM_T4 ? csaT * 16 : std::min(g * 16 + csaT * 16, 240u);
                for (uint32_t k = 0; k < 16; ++k)
                {
                    if (!written[from + k] || !written[from + k + 256])
                        return false;
                    out[g * 16 + k] = uint32_t(mem[from + k]) | uint32_t(mem[from + k + 256]) << 16;
                }
            }
            return true;
        }
        if (clut.cpsm != PSM_CT16 && clut.cpsm != PSM_CT16S)
            return false;
        Layout l{};
        layoutOf(clut.cpsm, l);
        const uint32_t n = t.psm == PSM_T4 ? 16 : 256;
        std::vector<uint16_t> mem(1024, 0);
        std::vector<uint8_t> written(1024, 0);
        // PCSX2 shifts the source by the CSA of the load (16 halfwords a step)
        const uint32_t base = clut.csa << 4;
        static constexpr uint8_t table[32] = {0, 2, 8, 10, 16, 18, 24, 26, 4, 6, 12, 14, 20, 22, 28, 30,
                                              1, 3, 9, 11, 17, 19, 25, 27, 5, 7, 13, 15, 21, 23, 29, 31};
        for (uint32_t i = 0; i < n; ++i)
        {
            uint32_t at;
            if (csm2)
                at = addressCT16(l, clut.cbp, texclut.cbw, texclut.cou * 16 + i, texclut.cov);
            else
                at = clut.cbp * 256u + 2u * ((i & ~31u) | table[i & 31]);
            mem[base + i] = uint16_t(vram[at] | vram[at + 1] << 8);
            written[base + i] = 1;
        }
        out.assign(n, 0);
        for (uint32_t i = 0; i < n; ++i)
        {
            if (!written[(t.csa << 4) + i])
                return false;
            out[i] = expand16(mem[(t.csa << 4) + i], texa);
        }
        return true;
    }

    inline uint64_t paletteHash(const std::vector<uint32_t> &entries)
    {
        return XXH3_64bits(entries.data(), entries.size() * sizeof(uint32_t));
    }

    inline uint32_t bits(const Tex0 &t)
    {
        return t.psm | (t.tw << 6) | (t.th << 10);
    }

    // The name's bits as HashCacheKey::Create and TextureName make them: PSM (6 bits), TW (4), TH (4), one unused, and
    // for the 24 and 16-bit colour formats TA0 (8 bits at 15), AEM (1 at 23) and TA1 (8 at 24).
    inline uint32_t bits(const Tex0 &t, const Texa &texa)
    {
        uint32_t b = bits(t);
        if (usesTexa(t.psm))
            b |= (texa.ta0 & 0xff) << 15 | (texa.aem & 1) << 23 | (texa.ta1 & 0xff) << 24;
        return b;
    }

    // The file name without its extension, as PCSX2's GetTextureFilename writes it.
    inline std::string name(uint64_t texture, uint64_t clut, uint32_t textureBits, bool withPalette)
    {
        char text[64];
        if (withPalette)
            std::snprintf(text, sizeof text, "%llx-%llx-%08x", (unsigned long long)texture, (unsigned long long)clut,
                          textureBits);
        else
            std::snprintf(text, sizeof text, "%llx-%08x", (unsigned long long)texture, textureBits);
        return text;
    }

    // The same with a region (the "-r<W>x<H>" part when either size is not 0) and a mipmap level ("-mip<N>" for N > 0),
    // as GetDumpFilename writes them.
    inline std::string name(uint64_t texture, uint64_t clut, uint32_t textureBits, bool withPalette, uint32_t regionWidth,
                            uint32_t regionHeight, uint32_t mipLevel)
    {
        char text[96];
        const unsigned long long th = texture, ch = clut;
        int n;
        if (regionWidth != 0 || regionHeight != 0)
        {
            if (withPalette)
                n = std::snprintf(text, sizeof text, "%llx-%llx-r%ux%u-%08x", th, ch, regionWidth, regionHeight, textureBits);
            else
                n = std::snprintf(text, sizeof text, "%llx-r%ux%u-%08x", th, regionWidth, regionHeight, textureBits);
        }
        else if (withPalette)
            n = std::snprintf(text, sizeof text, "%llx-%llx-%08x", th, ch, textureBits);
        else
            n = std::snprintf(text, sizeof text, "%llx-%08x", th, textureBits);
        if (mipLevel > 0)
            std::snprintf(text + n, sizeof text - size_t(n), "-mip%u", mipLevel);
        return text;
    }
}

#endif
