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
        // MKSM: what a block's content is known to be, which says where the texture it holds can be named from:
        // Valid, written by uploads only (the copy of GS memory kept from them, Shadow below, holds it); Unknown,
        // written by a local copy, an upload left unfinished or one of a format the copy does not write (named from
        // GS memory read back from the GPU); Drawn, in a buffer the GPU draws into (not named: never replaced).
        enum State : uint8_t
        {
            Valid = 0,
            Unknown = 1,
            Drawn = 2,
        };

        std::vector<uint64_t> tags = std::vector<uint64_t>(kBlocks, 0);
        std::vector<uint8_t> states = std::vector<uint8_t>(kBlocks, Valid); // GS memory starts cleared, as the copy
        std::vector<uint32_t> drawnBy = std::vector<uint32_t>(kBlocks, 0); // the drawing that marked a block Drawn
        // Which 4-byte words of a block were written by uploads since it was last drawn into or written unknown (the
        // copy holds them): a block drawn into, then uploaded again in part, holds what was uploaded (a palette of 16
        // colours is 64 bytes of a block), and is Valid again once every word was uploaded.
        std::vector<uint64_t> words = std::vector<uint64_t>(kBlocks, ~uint64_t(0));
        // A page's tag folds its 32 block tags, made again when one changed: a key folds pages, not blocks (an image
        // is made for a texture hundreds of times a frame). Its state is the worst of its blocks'.
        mutable std::vector<uint64_t> pageTags = std::vector<uint64_t>(kPages, 0);
        mutable std::vector<uint8_t> pageStates = std::vector<uint8_t>(kPages, Valid);
        mutable std::vector<uint8_t> pageDirty = std::vector<uint8_t>(kPages, 1);
        uint64_t serial = 0;

        void refresh(uint32_t page) const
        {
            if (!pageDirty[page])
                return;
            pageTags[page] = XXH3_64bits(&tags[size_t(page) * 32u], 32u * sizeof(uint64_t));
            const uint8_t *first = &states[size_t(page) * 32u];
            pageStates[page] = *std::max_element(first, first + 32);
            pageDirty[page] = 0;
        }

        uint64_t pageTag(uint32_t page) const
        {
            page &= kPages - 1;
            refresh(page);
            return pageTags[page];
        }

        uint8_t pageState(uint32_t page) const
        {
            page &= kPages - 1;
            refresh(page);
            return pageStates[page];
        }

        void set(uint32_t block, uint64_t tag)
        {
            tags[block] = tag;
            pageDirty[block >> 5] = 1;
        }

        void set(uint32_t block, uint64_t tag, uint8_t state)
        {
            tags[block] = tag;
            states[block] = state;
            words[block] = state == Valid ? ~uint64_t(0) : 0;
            pageDirty[block >> 5] = 1;
        }

        // A byte written by an upload (Shadow::write).
        void uploadedByte(uint32_t address)
        {
            address &= GSTextureHash::kVramSize - 1;
            words[address >> 8] |= uint64_t(1) << ((address >> 2) & 63);
        }

        bool knownByte(uint32_t address) const
        {
            address &= GSTextureHash::kVramSize - 1;
            return (words[address >> 8] >> ((address >> 2) & 63)) & 1;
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
            // a block written whole holds the upload only; one written in part keeps its state (the rest of it is
            // what it was)
            auto write = [&](uint32_t block, bool whole) {
                if (whole)
                    set(block, mix(hash, block), Valid);
                else
                {
                    set(block, mix(tags[block], mix(hash, block)));
                    if (states[block] != Valid && words[block] == ~uint64_t(0))
                        states[block] = Valid; // every word of it uploaded since (in parts)
                }
            };
            if (!forEachBlock(bp, bw, psm, x, y, w, h, write))
            {
                ++serial;
                forEachPage(bp, bw, x, y, w, h, [&](uint32_t block, bool) { set(block, mix(~serial, block), Unknown); });
            }
        }

        // Every block a tag of its own: what was followed before is not known any more.
        void forget()
        {
            ++serial;
            for (uint32_t block = 0; block < kBlocks; ++block)
                tags[block] = mix(~serial, block);
            std::fill(states.begin(), states.end(), uint8_t(Unknown));
            std::fill(words.begin(), words.end(), uint64_t(0));
            std::fill(pageDirty.begin(), pageDirty.end(), uint8_t(1));
        }

        // A write whose content is not known (a local copy, an upload left unfinished): new tags.
        void unknown(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
        {
            ++serial;
            auto write = [&](uint32_t block, bool) {
                set(block, mix(~serial, block), std::max<uint8_t>(states[block], Unknown));
            };
            if (!forEachBlock(bp, bw, psm, x, y, w, h, write))
                forEachPage(bp, bw, x, y, w, h, write);
        }

        // A rectangle of a buffer the GPU draws into (FRAME or ZBUF, its scissor): its blocks, new tags, Drawn.
        // `wholePages` for a depth buffer, whose blocks are not laid out as those of the colour format of its size:
        // the whole of each page it touches. `event` names the drawing that marked them (diagnostic).
        void drawn(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   bool wholePages, uint32_t event)
        {
            ++serial;
            std::vector<uint8_t> seen(wholePages ? kPages : 0, 0);
            auto mark = [&](uint32_t block, bool) {
                block &= kBlocks - 1;
                if (!wholePages)
                {
                    set(block, mix(~serial, block), Drawn);
                    drawnBy[block] = event;
                    return;
                }
                if (seen[block >> 5])
                    return;
                seen[block >> 5] = 1;
                for (uint32_t b = block & ~31u; b < (block & ~31u) + 32u; ++b)
                {
                    set(b, mix(~serial, b), Drawn);
                    drawnBy[b] = event;
                }
            };
            if (!forEachBlock(bp, bw, psm, x, y, w, h, mark))
                forEachPage(bp, bw, x, y, w, h, mark);
        }

        // The drawing that marked the first Drawn block of a texture image, 0 when none (diagnostic).
        uint32_t drawnEvent(const Created &c) const
        {
            const GSTextureHash::Tex0 t = GSTextureHash::Tex0::decode(c.regs[0]);
            uint32_t event = 0;
            forEachBlock(t.tbp0, t.tbw, t.psm, 0, 0, 1u << std::min(t.tw, 10u), 1u << std::min(t.th, 10u),
                         [&](uint32_t block, bool) {
                             block &= kBlocks - 1;
                             if (!event && states[block] == Drawn)
                                 event = drawnBy[block];
                         });
            forEachClutBlock(c, [&](uint32_t block, bool) {
                block &= kBlocks - 1;
                if (!event && states[block] == Drawn)
                    event = drawnBy[block] | 0x80000000u; // the palette's
            });
            return event;
        }

        // The cache key of a texture image: the tags of its pages and of its palette's, and the registers that name
        // it. False when the texture's format has no layout here.
        // The pages a texture image reads: the texture's, then its palette's. False for a format without a layout.
        template <typename F>
        static bool forEachKeyPage(const Created &c, F &&f)
        {
            using namespace GSTextureHash;
            const Tex0 t = Tex0::decode(c.regs[0]);
            if (!forEachPageOf(t.tbp0, t.tbw, t.psm, 1u << std::min(t.tw, 10u), 1u << std::min(t.th, 10u), f))
                return false;
            if (isPalette(t.psm))
            {
                const Tex0 clut = Tex0::decode(c.regs[6]);
                // a palette is at most 4 blocks (256 colours of CT32): its page, and the next when it may cross
                f(clut.cbp >> 5);
                if (((clut.cbp + 3u) >> 5) != (clut.cbp >> 5))
                    f((clut.cbp + 3u) >> 5);
            }
            return true;
        }

        bool key(const Created &c, uint64_t &out) const
        {
            using namespace GSTextureHash;
            const Tex0 t = Tex0::decode(c.regs[0]);
            uint64_t h = mix(c.regs[0], c.regs[2]);
            if (isPalette(t.psm))
                h = mix(h, c.regs[6] & (((uint64_t(1) << 24) - 1) << 37)); // CBP, CPSM, CSM, CSA
            if (!forEachKeyPage(c, [&](uint32_t page) { h = mix(h, pageTag(page)); }))
                return false;
            out = h;
            return true;
        }

        // MKSM: the worst state of the blocks a texture image reads, its texture's and its palette's (Valid when every
        // one was written by uploads only). By block, not by page: a page drawn into in part (a render target before
        // it), whose texture blocks were uploaded again whole, holds a texture again. Called for new keys only.
        uint8_t state(const Created &c) const
        {
            using namespace GSTextureHash;
            const Tex0 t = Tex0::decode(c.regs[0]);
            uint8_t worst = Valid;
            auto see = [&](uint32_t block, bool) { worst = std::max(worst, states[block & (kBlocks - 1)]); };
            if (!forEachBlock(t.tbp0, t.tbw, t.psm, 0, 0, 1u << std::min(t.tw, 10u), 1u << std::min(t.th, 10u), see))
                return Unknown;
            // the palette: Valid when every byte it is read from was uploaded since its block was drawn into
            if (isPalette(t.psm))
            {
                const Tex0 clut = Tex0::decode(c.regs[6]);
                const bool c32 = clut.cpsm == PSM_CT32 || clut.cpsm == PSM_CT24;
                Layout l{};
                layoutOf(c32 ? PSM_CT32 : PSM_CT16, l);
                const uint32_t cw = t.psm == PSM_T4 ? 8u : 16u, ch = t.psm == PSM_T4 ? 2u : 16u;
                bool known = true;
                for (uint32_t y = 0; y < ch && known; ++y)
                    for (uint32_t x = 0; x < cw && known; ++x)
                        known = knownByte(c32 ? addressCT32(l, clut.cbp, 1, x, y) : addressCT16(l, clut.cbp, 1, x, y));
                if (!known)
                    forEachClutBlock(c, see);
            }
            return worst;
        }

        // The blocks a texture's palette is read from: 16 colours one block, 256 colours of CT32 four, of CT16 two.
        template <typename F>
        static void forEachClutBlock(const Created &c, F &&f)
        {
            using namespace GSTextureHash;
            const Tex0 t = Tex0::decode(c.regs[0]);
            if (!isPalette(t.psm))
                return;
            const Tex0 clut = Tex0::decode(c.regs[6]);
            const uint32_t n = t.psm == PSM_T4 ? 1u : (clut.cpsm == PSM_CT32 || clut.cpsm == PSM_CT24 ? 4u : 2u);
            for (uint32_t b = 0; b < n; ++b)
                f(clut.cbp + b, false);
        }
    };

    // MKSM: a copy of GS memory written from the uploads (host to local transfers) as the GS writes them, so a texture
    // can be named without reading GS memory back from the GPU. Formats CT32, CT24, CT16, CT16S, T8 and T4.
    struct Shadow
    {
        std::vector<uint8_t> vram = std::vector<uint8_t>(GSTextureHash::kVramSize, 0);

        // Writes an upload: BITBLTBUF, TRXPOS and TRXREG as given, `data` its pixels row by row. False for a format
        // it does not write.
        bool write(uint64_t bitblt, uint64_t trxpos, uint64_t trxreg, const uint8_t *data, size_t size,
                   BlockTags *tags = nullptr)
        {
            using namespace GSTextureHash;
            const uint32_t dbp = uint32_t(bitblt >> 32) & 0x3fff, dbw = uint32_t(bitblt >> 48) & 0x3f;
            const uint32_t psm = uint32_t(bitblt >> 56) & 0x3f;
            const uint32_t x0 = uint32_t(trxpos >> 32) & 0x7ff, y0 = uint32_t(trxpos >> 48) & 0x7ff;
            const uint32_t w = uint32_t(trxreg) & 0xfff, h = uint32_t(trxreg >> 32) & 0xfff;
            Layout l{};
            if (!layoutOf(psm, l))
                return false;
            const uint32_t bitsPer = psm == PSM_CT32 ? 32u : psm == PSM_CT24 ? 24u : psm == PSM_T8 ? 8u : psm == PSM_T4 ? 4u : 16u;
            const size_t pixels = std::min<size_t>(size_t(w) * h, size * 8u / bitsPer);
            uint8_t *v = vram.data();
            for (size_t i = 0; i < pixels; ++i)
            {
                const uint32_t x = (x0 + uint32_t(i % w)) & 2047u, y = (y0 + uint32_t(i / w)) & 2047u;
                uint32_t a = 0;
                switch (psm)
                {
                case PSM_CT32:
                    a = addressCT32(l, dbp, dbw, x, y);
                    std::copy(data + i * 4u, data + i * 4u + 4u, v + a);
                    break;
                case PSM_CT24:
                    a = addressCT32(l, dbp, dbw, x, y);
                    std::copy(data + i * 3u, data + i * 3u + 3u, v + a);
                    break;
                case PSM_CT16:
                case PSM_CT16S:
                    a = addressCT16(l, dbp, dbw, x, y);
                    std::copy(data + i * 2u, data + i * 2u + 2u, v + a);
                    break;
                case PSM_T8:
                    a = blockNumber(l, dbp, dbw, x, y) * 256u + GSPSMT8::columnTable8[y & 15][x & 15];
                    v[a] = data[i];
                    break;
                case PSM_T4:
                {
                    const uint8_t index = (i & 1) ? uint8_t(data[i / 2] >> 4) : uint8_t(data[i / 2] & 15);
                    const uint32_t nibble = GSPSMT4::columnTable4[y & 15][x & 31];
                    a = blockNumber(l, dbp, dbw, x, y) * 256u + nibble / 2;
                    uint8_t &byte = v[a];
                    byte = (nibble & 1) ? uint8_t((byte & 0x0f) | (index << 4)) : uint8_t((byte & 0xf0) | index);
                    break;
                }
                }
                // a word counts as uploaded when any of it was (a 4-bit or 8-bit upload writes it in pieces; the
                // rest of a word written in part is the texture's own, uploaded by the same transfer or the next)
                if (tags)
                    tags->uploadedByte(a);
            }
            return true;
        }
    };
}

#endif
