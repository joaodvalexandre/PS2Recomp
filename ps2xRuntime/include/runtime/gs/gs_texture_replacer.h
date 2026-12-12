#ifndef PS2_GS_TEXTURE_REPLACER_H
#define PS2_GS_TEXTURE_REPLACER_H

// MKSM: which of paraLLEl-GS's cached texture images can take a replacement from a pack in PCSX2's format, and the
// pack key (the fields of PCSX2's file name) of one from GS memory. The images come from the hook of
// gs_texture_replacement_hook.h; the backend (gs_parallel_backend.cpp, PS2X_HD_TEXTURES) loads and binds them.
// Standard C++ only.

#include "runtime/gs/gs_texture_hash.h"
#include "runtime/gs/gs_texture_pack_index.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace GSTextureReplace
{
    // A cached texture image made by paraLLEl-GS (TextureReplacementHook::created)
    struct Created
    {
        uint64_t cookie = 0;
        uint64_t regs[7] = {};   // TEX0, TEX1, TEXA, CLAMP, MIPTBP1, MIPTBP2, TEX0 of the last CLUT load
        uint32_t rect[5] = {};   // x, y, width, height, levels of the image
        uint32_t samples = 1;
        bool longTerm = false;
    };

    enum class Skip
    {
        None,
        ShortTerm,    // not kept across render passes: possible render-target feedback (PCSX2 never names those)
        SuperSampled, // the arrayed image path
        Part,         // the image reaches past the texture (a wrapped part)
        RegionRepeat, // REGION_REPEAT is applied while the image is built, not when it is sampled
        Format,       // a format PCSX2's names do not cover here (depth, T8H/T4HL/T4HH)
        Count
    };

    inline const char *skipName(Skip s)
    {
        switch (s)
        {
        case Skip::None: return "replaceable";
        case Skip::ShortTerm: return "short-term";
        case Skip::SuperSampled: return "super-sampled";
        case Skip::Part: return "part of the texture";
        case Skip::RegionRepeat: return "region repeat";
        case Skip::Format: return "format";
        default: return "?";
        }
    }

    // Whether the image can be swapped for a replacement picture of the whole texture: a part of the texture inside
    // it, as a long-term resource texture. A mipmapped texture is named by its level 0 (as this pack's names are); the
    // replacement's own mip chain stands for the GS levels.
    inline Skip eligibility(const Created &c)
    {
        using namespace GSTextureHash;
        const Tex0 t = Tex0::decode(c.regs[0]);
        if (!c.longTerm)
            return Skip::ShortTerm;
        if (c.samples != 1)
            return Skip::SuperSampled;
        const uint32_t w = 1u << std::min(t.tw, 10u), h = 1u << std::min(t.th, 10u);
        // An image of part of the texture is fine (the replacement is sampled over the whole texture), as long as
        // the part is inside it.
        if (uint64_t(c.rect[0]) + c.rect[2] > w || uint64_t(c.rect[1]) + c.rect[3] > h)
            return Skip::Part;
        const uint64_t clamp = c.regs[3];
        if ((clamp & 3) == 3 || ((clamp >> 2) & 3) == 3)
            return Skip::RegionRepeat;
        if (!handled(t.psm))
            return Skip::Format;
        return Skip::None;
    }

    // The pack key of a texture as PCSX2 names it (no region, no mipmaps), its palette read from the CBP of its own
    // TEX0 (CSM1). False when the palette cannot be read.
    inline bool keyOf(const uint8_t *vram, const Created &c, GSTexturePack::Key &out)
    {
        using namespace GSTextureHash;
        const Tex0 t = Tex0::decode(c.regs[0]);
        const Texa texa = Texa::decode(c.regs[2]);
        uint64_t clutHash = 0;
        if (isPalette(t.psm))
        {
            std::vector<uint32_t> entries;
            // The palette is read where the last CLUT load read it: the draw's TEX0 has no CBP in paraLLEl-GS.
            if (!paletteFull(vram, Tex0::decode(c.regs[6]), t, texa, Texclut(), entries))
                return false;
            clutHash = paletteHash(entries);
        }
        out = {};
        out.texHash = textureHash(vram, t, texa);
        out.clutHash = clutHash;
        out.bits = bits(t, texa);
        return true;
    }

    // Content tags of GS memory, one per 256-byte block, kept from the uploads seen in the GIF data: a block an upload
    // covers whole takes the upload's hash, one it covers in part mixes it in, a local copy gives its blocks a tag of
    // their own. A texture whose blocks (and palette blocks) carry the same tags as before holds the same pixels, as
    // long as nothing but uploads and copies wrote them: its pack key needs no new read of GS memory. Drawing is not
    // seen; the textures replaced are uploaded game art, not render targets.
    struct BlockTags
    {
        static constexpr uint32_t kBlocks = GSTextureHash::kVramSize / 256;
        static constexpr uint32_t kPages = kBlocks / 32;
        std::vector<uint64_t> tags = std::vector<uint64_t>(kBlocks, 0);
        // A page's tag folds its 32 block tags, made again when one changed: a key folds pages, not blocks (an image
        // is made for a texture hundreds of times a frame).
        mutable std::vector<uint64_t> pageTags = std::vector<uint64_t>(kPages, 0);
        mutable std::vector<uint8_t> pageDirty = std::vector<uint8_t>(kPages, 1);
        uint64_t serial = 0;

        uint64_t pageTag(uint32_t page) const
        {
            page &= kPages - 1;
            if (pageDirty[page])
            {
                pageTags[page] = XXH3_64bits(&tags[size_t(page) * 32u], 32u * sizeof(uint64_t));
                pageDirty[page] = 0;
            }
            return pageTags[page];
        }

        void set(uint32_t block, uint64_t tag)
        {
            tags[block] = tag;
            pageDirty[block >> 5] = 1;
        }

        // The pages a buffer rectangle from (0, 0) touches: its pages, and the next of each when the base is not at
        // a page start.
        template <typename F>
        static bool forEachPageOf(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t w, uint32_t h, F &&f)
        {
            GSTextureHash::Layout l{};
            if (!GSTextureHash::layoutOf(psm, l))
                return false;
            const uint32_t pagesPerRow = std::max<uint32_t>(1u, (bw * 64u) >> l.pageShiftX);
            const uint32_t across = std::max<uint32_t>(1u, (w + (1u << l.pageShiftX) - 1) >> l.pageShiftX);
            const uint32_t down = std::max<uint32_t>(1u, (h + (1u << l.pageShiftY) - 1) >> l.pageShiftY);
            const bool straddles = (bp & 31u) != 0;
            for (uint32_t py = 0; py < down; ++py)
                for (uint32_t px = 0; px < across; ++px)
                {
                    const uint32_t page = (bp >> 5) + py * pagesPerRow + px;
                    f(page);
                    if (straddles)
                        f(page + 1);
                }
            return true;
        }

        static uint64_t mix(uint64_t a, uint64_t b)
        {
            uint64_t z = a ^ (b + 0x9E3779B97F4A7C15ull + (a << 6) + (a >> 2));
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            return z ^ (z >> 31);
        }

        // Calls f(block, whole) for each block a rectangle of a buffer (base block bp, width bw in 64-pixel units)
        // touches; false for a format without a block layout here.
        template <typename F>
        static bool forEachBlock(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                 F &&f)
        {
            GSTextureHash::Layout l{};
            if (!GSTextureHash::layoutOf(psm, l))
                return false;
            if (!w || !h)
                return true;
            const uint32_t pagesPerRow = std::max<uint32_t>(1u, (bw * 64u) >> l.pageShiftX);
            const uint32_t blockW = 1u << l.blockShiftX, blockH = 1u << l.blockShiftY;
            for (uint32_t by = y >> l.blockShiftY; by <= (y + h - 1) >> l.blockShiftY; ++by)
                for (uint32_t bx = x >> l.blockShiftX; bx <= (x + w - 1) >> l.blockShiftX; ++bx)
                {
                    const uint32_t px = bx << l.blockShiftX, py = by << l.blockShiftY;
                    const bool whole = px >= x && py >= y && px + blockW <= x + w && py + blockH <= y + h;
                    const uint32_t page = (py >> l.pageShiftY) * pagesPerRow + (px >> l.pageShiftX);
                    const uint32_t column = bx & (l.columns - 1), row = by & (l.rows - 1);
                    f((bp + page * 32u + l.blockTable[row * l.columns + column]) & (kBlocks - 1), whole);
                }
            return true;
        }

        // The blocks a transfer of another format may touch: the pages of the rectangle, as CT32 pages, and the next.
        template <typename F>
        static void forEachPage(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, F &&f)
        {
            if (!w || !h)
                return;
            const uint32_t pagesPerRow = std::max<uint32_t>(1u, bw);
            for (uint32_t py = y >> 5; py <= (y + h - 1) >> 5; ++py)
                for (uint32_t px = x >> 6; px <= ((x + w - 1) >> 6) + 1; ++px)
                    for (uint32_t b = 0; b < 32; ++b)
                        f((bp + (py * pagesPerRow + px) * 32u + b) & (kBlocks - 1), false);
        }

        // An upload of hash `hash` to a rectangle of a buffer.
        void upload(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    uint64_t hash)
        {
            auto write = [&](uint32_t block, bool whole) {
                set(block, whole ? mix(hash, block) : mix(tags[block], mix(hash, block)));
            };
            if (!forEachBlock(bp, bw, psm, x, y, w, h, write))
            {
                ++serial;
                forEachPage(bp, bw, x, y, w, h, [&](uint32_t block, bool) { set(block, mix(~serial, block)); });
            }
        }

        // Every block a tag of its own: what was followed before is not known any more.
        void forget()
        {
            ++serial;
            for (uint32_t block = 0; block < kBlocks; ++block)
                tags[block] = mix(~serial, block);
            std::fill(pageDirty.begin(), pageDirty.end(), uint8_t(1));
        }

        // A write whose content is not known (a local copy, an upload left unfinished): new tags.
        void unknown(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
        {
            ++serial;
            auto write = [&](uint32_t block, bool) { set(block, mix(~serial, block)); };
            if (!forEachBlock(bp, bw, psm, x, y, w, h, write))
                forEachPage(bp, bw, x, y, w, h, write);
        }

        // The cache key of a texture image: the tags of its pages and of its palette's, and the registers that name
        // it. False when the texture's format has no layout here.
        bool key(const Created &c, uint64_t &out) const
        {
            using namespace GSTextureHash;
            const Tex0 t = Tex0::decode(c.regs[0]);
            uint64_t h = mix(c.regs[0], c.regs[2]);
            auto fold = [&](uint32_t page) { h = mix(h, pageTag(page)); };
            if (!forEachPageOf(t.tbp0, t.tbw, t.psm, 1u << std::min(t.tw, 10u), 1u << std::min(t.th, 10u), fold))
                return false;
            if (isPalette(t.psm))
            {
                const Tex0 clut = Tex0::decode(c.regs[6]);
                h = mix(h, c.regs[6] & (((uint64_t(1) << 24) - 1) << 37)); // CBP, CPSM, CSM, CSA
                // a palette is at most 4 blocks (256 colours of CT32): its page, and the next when it may cross
                fold(clut.cbp >> 5);
                if (((clut.cbp + 3u) >> 5) != (clut.cbp >> 5))
                    fold((clut.cbp + 3u) >> 5);
            }
            out = h;
            return true;
        }
    };
}

#endif
