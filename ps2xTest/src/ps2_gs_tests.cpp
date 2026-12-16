#include "MiniTest.h"
#include "runtime/ps2_memory.h"
#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/gs/gs_threaded_cooked_backend.h" // MKSM: patch 0114
#include "runtime/ee_scheduler.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/gs_texture_cache.h"
#include "runtime/gs/gs_texture_hash.h"
#include "runtime/gs/gs_texture_pack_index.h"
#include "runtime/gs/gs_texture_replacer.h"
#include "runtime/gs/gs_texture_residency.h"
#include "runtime/gs/gs_texture_overlay.h" // MKSM: patch 0101
#include "runtime/gs/gs_native_rules.h"   // MKSM: patch 0102
#include "Stubs/Helpers/Support.h"
#include "Stubs/GS.h"
#include "ps2_host_aspect.h"
#include "ps2_host_overlay.h"
#include "ps2_host_pacing.h"

#include <algorithm>
#include <sstream>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>
#include <memory>

using namespace ps2_syscalls;

namespace
{
    // MKSM: a backend that takes raw GS commands, like upstream's paraLLEl-GS backend (feature/performance-patch-1),
    // recording what the frontend hands it (upstream's ps2xTest/gs_cache/gs_raw_routing_tests.cpp).
    // MKSM: a backend that hands over scanned fields with their numbers (a GPU backend's raw fields).
    struct FieldBackend final : GSRasterBackend
    {
        std::vector<PresentationFrame> frames;
        size_t next = 0;
        void Initialize(uint8_t *, uint32_t) override {}
        void Reset() override {}
        bool UsesRawCommands() const override { return true; }
        void Submit(const GSPrimitiveBatch &) override {}
        void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override {}
        void BeginTransfer(const GSTransferCommand &) override {}
        void UploadImage(const uint8_t *, uint32_t) override {}
        void Flush() override {}
        void TextureFlush() override {}
        void Sync(GSSyncReason) override {}
        PresentationFrame Present(const GSPresentationRequest &) override
        {
            return next < frames.size() ? frames[next++] : PresentationFrame{};
        }
        bool ClearFramebuffer(const GSContext &, uint32_t) override { return true; }
        uint32_t ConsumeLocalToHostBytes(uint8_t *, uint32_t) override { return 0u; }
        uint32_t ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const override { return 0u; }
        void WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override {}
        void SnapshotVram(std::vector<uint8_t> &out) const override { out.assign(4u * 1024u * 1024u, 0u); }
        GSTransferSnapshot GetTransferSnapshot() const override { return {}; }
    };

    struct RawCommandBackend final : GSRasterBackend
    {
        std::vector<GifArbiterPacket> packets;
        std::vector<std::pair<uint8_t, uint64_t>> registers;
        std::vector<uint8_t> image;
        unsigned batches = 0, cluts = 0, transfers = 0, vblanks = 0;
        uint32_t vblankField = 99u;
        bool vblankDeinterlace = false;

        void Initialize(uint8_t *, uint32_t) override {}
        void Reset() override {}
        bool UsesRawCommands() const override { return true; }
        void ProcessGIF(uint32_t path, const uint8_t *data, uint32_t size) override
        {
            packets.push_back({GifPathId(path), false, false, {data, data + size}});
        }
        void WriteRegisterRaw(uint8_t addr, uint64_t value) override { registers.emplace_back(addr, value); }
        void ReadRegisterState(GSDebugSnapshot &s) const override { s.ctx[0].frame.fbp = 37; }
        void Submit(const GSPrimitiveBatch &) override { ++batches; }
        void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override { ++cluts; }
        void BeginTransfer(const GSTransferCommand &) override { ++transfers; }
        void UploadImage(const uint8_t *data, uint32_t size) override { image.insert(image.end(), data, data + size); }
        void Flush() override {}
        void TextureFlush() override {}
        void Sync(GSSyncReason) override {}
        PresentationFrame Present(const GSPresentationRequest &) override
        {
            PresentationFrame out; // a picture the backend has deinterlaced itself, as paraLLEl-GS does
            out.width = 640u;
            out.height = 256u;
            out.pixels.assign(640u * 256u * 4u, 0x80u);
            out.deinterlaced = true;
            return out;
        }
        bool ClearFramebuffer(const GSContext &, uint32_t) override { return true; }
        uint32_t ConsumeLocalToHostBytes(uint8_t *, uint32_t) override { return 0u; }
        uint32_t ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const override { return 0u; }
        void WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override {}
        void SnapshotVram(std::vector<uint8_t> &out) const override { out.assign(4u * 1024u * 1024u, 0u); }
        GSTransferSnapshot GetTransferSnapshot() const override { return {}; }
        void VBlank(const GSPresentationRequest &request) override
        {
            ++vblanks;
            vblankField = request.field;
            vblankDeinterlace = request.deinterlace;
        }
    };
}

namespace
{
    std::atomic<uint32_t> g_gsSyncCallbackHits{0u};
    std::atomic<uint32_t> g_gsSyncCallbackLastTick{0u};
    std::atomic<int32_t> g_gsSyncFirstField{-1};
    std::atomic<int32_t> g_gsSyncSecondField{-1};
    std::atomic<uint32_t> g_gsSyncCallbackSp{0u};
    std::atomic<uint32_t> g_gsSyncCallbackGp{0u};
    std::atomic<uint32_t> g_gsSyncCallbackPrevious{0u};

    constexpr uint32_t kGsSyncWait0Pc = 0x0011F000u;
    constexpr uint32_t kGsSyncResume0Pc = 0x0011F010u;
    constexpr uint32_t kGsSyncWait1Pc = 0x0011F020u;
    constexpr uint32_t kGsSyncResume1Pc = 0x0011F030u;
    constexpr uint32_t kGsCallbackMainPc = 0x0011F040u;
    constexpr uint32_t kGsCallbackResumePc = 0x0011F050u;
    constexpr uint32_t kGsCallbackPc = 0x00120000u;
    constexpr uint32_t kGsCallbackGp = 0x0036A7F0u;
    constexpr uint32_t kGsCallbackCallerSp = 0x00123450u;

    static_assert(sizeof(GsImageMem) == 12, "GsImageMem size mismatch");

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    void setRegU64(R5900Context &ctx, int reg, uint64_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    uint32_t getRegU32Test(const R5900Context &ctx, int reg)
    {
        return ::getRegU32(&ctx, reg);
    }

    uint64_t getReturnU64(const R5900Context &ctx)
    {
        const uint64_t lo = static_cast<uint64_t>(getRegU32Test(ctx, 2));
        const uint64_t hi = static_cast<uint64_t>(getRegU32Test(ctx, 3));
        return lo | (hi << 32);
    }

    uint64_t makeGifTag(uint16_t nloop, uint8_t flg, uint8_t nreg, bool eop = true)
    {
        uint64_t tag = static_cast<uint64_t>(nloop & 0x7FFFu);
        if (eop)
            tag |= (1ull << 15);
        tag |= (static_cast<uint64_t>(flg & 0x3u) << 58);
        tag |= (static_cast<uint64_t>(nreg & 0xFu) << 60);
        return tag;
    }

    void appendU64(std::vector<uint8_t> &dst, uint64_t value)
    {
        const size_t pos = dst.size();
        dst.resize(pos + sizeof(uint64_t));
        std::memcpy(dst.data() + pos, &value, sizeof(uint64_t));
    }

    void appendGifAd(std::vector<uint8_t> &dst, uint64_t value, uint64_t reg)
    {
        appendU64(dst, value);
        appendU64(dst, reg);
    }

    template <typename Predicate>
    bool waitUntil(Predicate pred, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (pred())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        return pred();
    }

    void testGsSyncVCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;

        g_gsSyncCallbackLastTick.store(getRegU32(ctx, 4), std::memory_order_relaxed);
        g_gsSyncCallbackSp.store(getRegU32(ctx, 29), std::memory_order_relaxed);
        g_gsSyncCallbackGp.store(getRegU32(ctx, 28), std::memory_order_relaxed);
        g_gsSyncCallbackHits.fetch_add(1u, std::memory_order_relaxed);
        ctx->pc = 0u;
    }

    void testGsSyncWait0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = kGsSyncResume0Pc;
        ps2_stubs::sceGsSyncV(rdram, ctx, runtime);
    }

    void testGsSyncResume0(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_gsSyncFirstField.store(static_cast<int32_t>(getRegU32(ctx, 2)), std::memory_order_release);
        ctx->pc = kGsSyncWait1Pc;
    }

    void testGsSyncWait1(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = kGsSyncResume1Pc;
        ps2_stubs::sceGsSyncV(rdram, ctx, runtime);
    }

    void testGsSyncResume1(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_gsSyncSecondField.store(static_cast<int32_t>(getRegU32(ctx, 2)), std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void testGsCallbackMain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setRegU32(*ctx, 4, kGsCallbackPc);
        setRegU32(*ctx, 28, kGsCallbackGp);
        setRegU32(*ctx, 29, kGsCallbackCallerSp);
        ctx->pc = kGsCallbackResumePc;
        ps2_stubs::sceGsSyncVCallback(rdram, ctx, runtime);
        g_gsSyncCallbackPrevious.store(getRegU32(ctx, 2), std::memory_order_release);
        ps2_syscalls::WaitVSyncTick(rdram, ctx, runtime, -1);
    }

    void testGsCallbackResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void writeGsImageTest(uint8_t *rdram, uint32_t addr, const GsImageMem &image)
    {
        std::memcpy(rdram + addr, &image, sizeof(image));
    }

    void writeGsImageTest(std::vector<uint8_t> &rdram, uint32_t addr, const GsImageMem &image)
    {
        writeGsImageTest(rdram.data(), addr, image);
    }

    void writePSMT4Texel(std::vector<uint8_t> &vram, uint32_t tbp, uint32_t tbw, uint32_t x, uint32_t y, uint8_t index)
    {
        const uint32_t nibbleAddr = GSPSMT4::addrPSMT4(tbp, tbw, x, y);
        const uint32_t byteOff = nibbleAddr >> 1;
        uint8_t &packed = vram[byteOff];
        if ((nibbleAddr & 1u) != 0u)
        {
            packed = static_cast<uint8_t>((packed & 0x0Fu) | ((index & 0x0Fu) << 4));
        }
        else
        {
            packed = static_cast<uint8_t>((packed & 0xF0u) | (index & 0x0Fu));
        }
    }

    uint32_t referenceAddrPSMT4(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
    {
        static constexpr uint8_t kBlockTable4[8][4] = {
            {0, 2, 8, 10},
            {1, 3, 9, 11},
            {4, 6, 12, 14},
            {5, 7, 13, 15},
            {16, 18, 24, 26},
            {17, 19, 25, 27},
            {20, 22, 28, 30},
            {21, 23, 29, 31},
        };

        static constexpr uint16_t kColumnTable4[16][32] = {
            {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
            {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
            {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
            {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63},
            {192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174},
            {208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190},
            {129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239},
            {145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255},
            {256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366},
            {272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382},
            {321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303},
            {337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319},
            {448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430},
            {464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446},
            {385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495},
            {401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511},
        };

        const uint32_t pagesPerRow = ((width >> 1u) != 0u) ? (width >> 1u) : 1u;
        const uint32_t page = (block >> 5u) + (y >> 7u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTable4[(y >> 4u) & 7u][(x >> 5u) & 3u];
        const uint32_t pageOffset = (blockId >> 5u) << 14u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 14u) + pageOffset + localBlock * 512u + kColumnTable4[y & 0x0Fu][x & 0x1Fu];
    }

    void writeReferencePSMT4Texel(std::vector<uint8_t> &vram, uint32_t tbp, uint32_t tbw, uint32_t x, uint32_t y, uint8_t index)
    {
        const uint32_t nibbleAddr = referenceAddrPSMT4(tbp, tbw, x, y);
        const uint32_t byteOff = nibbleAddr >> 1;
        uint8_t &packed = vram[byteOff];
        if ((nibbleAddr & 1u) != 0u)
        {
            packed = static_cast<uint8_t>((packed & 0x0Fu) | ((index & 0x0Fu) << 4));
        }
        else
        {
            packed = static_cast<uint8_t>((packed & 0xF0u) | (index & 0x0Fu));
        }
    }

    uint32_t referenceAddrPSMT8(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
    {
        static constexpr uint8_t kBlockTable8[4][8] = {
            {0, 1, 4, 5, 16, 17, 20, 21},
            {2, 3, 6, 7, 18, 19, 22, 23},
            {8, 9, 12, 13, 24, 25, 28, 29},
            {10, 11, 14, 15, 26, 27, 30, 31},
        };

        static constexpr uint8_t kColumnTable8[16][16] = {
            {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54},
            {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
            {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23},
            {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31},
            {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86},
            {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
            {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119},
            {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
            {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182},
            {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
            {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151},
            {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
            {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214},
            {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
            {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247},
            {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255},
        };

        const uint32_t pagesPerRow = ((width >> 1u) != 0u) ? (width >> 1u) : 1u;
        const uint32_t page = (block >> 5u) + (y >> 6u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTable8[(y >> 4u) & 3u][(x >> 4u) & 7u];
        const uint32_t pageOffset = (blockId >> 5u) << 13u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 13u) + pageOffset + localBlock * 256u + kColumnTable8[y & 0x0Fu][x & 0x0Fu];
    }

    uint32_t referenceAddrPSMCT32(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
    {
        static constexpr uint8_t kBlockTable32[4][8] = {
            {0, 1, 4, 5, 16, 17, 20, 21},
            {2, 3, 6, 7, 18, 19, 22, 23},
            {8, 9, 12, 13, 24, 25, 28, 29},
            {10, 11, 14, 15, 26, 27, 30, 31},
        };

        static constexpr uint8_t kColumnTable32[8][8] = {
            {0, 1, 4, 5, 8, 9, 12, 13},
            {2, 3, 6, 7, 10, 11, 14, 15},
            {16, 17, 20, 21, 24, 25, 28, 29},
            {18, 19, 22, 23, 26, 27, 30, 31},
            {32, 33, 36, 37, 40, 41, 44, 45},
            {34, 35, 38, 39, 42, 43, 46, 47},
            {48, 49, 52, 53, 56, 57, 60, 61},
            {50, 51, 54, 55, 58, 59, 62, 63},
        };

        const uint32_t pagesPerRow = (width != 0u) ? width : 1u;
        const uint32_t page = (block >> 5u) + (y >> 5u) * pagesPerRow + (x >> 6u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTable32[(y >> 3u) & 3u][(x >> 3u) & 7u];
        const uint32_t pageOffset = (blockId >> 5u) << 13u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 13u) + pageOffset + localBlock * 256u +
               static_cast<uint32_t>(kColumnTable32[y & 0x7u][x & 0x7u]) * 4u;
    }

    void writeReferencePSMCT32Pixel(std::vector<uint8_t> &vram,
                                    uint32_t fbp,
                                    uint32_t fbw,
                                    uint32_t x,
                                    uint32_t y,
                                    uint32_t pixel)
    {
        const uint32_t off = referenceAddrPSMCT32(fbp, (fbw != 0u) ? fbw : 1u, x, y);
        std::memcpy(vram.data() + off, &pixel, sizeof(pixel));
    }

    uint32_t readReferencePSMCT32Pixel(const std::vector<uint8_t> &vram,
                                       uint32_t fbp,
                                       uint32_t fbw,
                                       uint32_t x,
                                       uint32_t y)
    {
        const uint32_t off = referenceAddrPSMCT32(fbp, (fbw != 0u) ? fbw : 1u, x, y);
        uint32_t pixel = 0u;
        std::memcpy(&pixel, vram.data() + off, sizeof(pixel));
        return pixel;
    }

    uint32_t frameBaseToBlock(uint32_t fbp)
    {
        return fbp << 5u;
    }

    void writeReferenceFramePSMCT32Pixel(std::vector<uint8_t> &vram,
                                         uint32_t fbp,
                                         uint32_t fbw,
                                         uint32_t x,
                                         uint32_t y,
                                         uint32_t pixel)
    {
        writeReferencePSMCT32Pixel(vram, frameBaseToBlock(fbp), fbw, x, y, pixel);
    }

    uint32_t readReferenceFramePSMCT32Pixel(const std::vector<uint8_t> &vram,
                                            uint32_t fbp,
                                            uint32_t fbw,
                                            uint32_t x,
                                            uint32_t y)
    {
        return readReferencePSMCT32Pixel(vram, frameBaseToBlock(fbp), fbw, x, y);
    }

    void expectGuestHeapReusable(TestCase &t, PS2Runtime &runtime, const char *message)
    {
        const uint32_t expectedBase = runtime.guestHeapBase();
        const uint32_t probe = runtime.guestMalloc(16u, 16u);
        t.Equals(probe, expectedBase, message);
        runtime.guestFree(probe);
    }

    struct GsPixelTestResult
    {
        uint32_t framebuffer = 0u;
        uint32_t depth = 0u;
    };

    GsPixelTestResult drawGsPixelForTests(uint8_t framePsm,
                                          uint64_t testReg,
                                          bool zmask,
                                          uint32_t initialFramebuffer,
                                          uint32_t initialDepth,
                                          uint8_t sourceAlpha)
    {
        constexpr uint32_t kFrameBlock = 0u;
        constexpr uint32_t kDepthBlock = 32u;
        constexpr uint32_t kSourceDepth = 0x22222222u;

        std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
        GS gs;
        gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

        gs.WriteVram(framePsm, kFrameBlock, 1u, 0u, 0u, initialFramebuffer);
        gs.WriteVram(GS_PSM_Z32, kDepthBlock, 1u, 0u, 0u, initialDepth);

        const uint64_t frame =
            (1ull << 16) |
            (static_cast<uint64_t>(framePsm) << 24);
        const uint64_t zbuf =
            1ull |
            (static_cast<uint64_t>(zmask ? 1u : 0u) << 32);
        const uint64_t rgbaq =
            (0x12ull << 0) |
            (0x34ull << 8) |
            (0x56ull << 16) |
            (static_cast<uint64_t>(sourceAlpha) << 24) |
            (0x3F800000ull << 32);

        gs.writeRegister(GS_REG_FRAME_1, frame);
        gs.writeRegister(GS_REG_ZBUF_1, zbuf);
        gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
        gs.writeRegister(GS_REG_TEST_1, testReg);
        gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
        gs.writeRegister(GS_REG_RGBAQ, rgbaq);
        gs.writeRegister(GS_REG_XYZ2, static_cast<uint64_t>(kSourceDepth) << 32);

        return {
            gs.ReadVram(framePsm, kFrameBlock, 1u, 0u, 0u),
            gs.ReadVram(GS_PSM_Z32, kDepthBlock, 1u, 0u, 0u),
        };
    }
}

namespace
{
    // MKSM: a backend that records the commands it runs, for the threaded GS backend's tests.
    class RecordingGsBackend final : public GSRasterBackend
    {
    public:
        struct Event
        {
            int op = 0; // 1 GIF, 2 register, 3 vblank, 4 flush
            uint32_t small = 0;
            uint64_t arg = 0;
            std::vector<uint8_t> data;
            std::thread::id thread;
        };

        std::vector<Event> events; // read by the test only after a call that drains the queue
        void Initialize(uint8_t *, uint32_t) override {}
        void Reset() override {}
        bool UsesRawCommands() const override { return true; }
        void ProcessGIF(uint32_t path, const uint8_t *data, uint32_t size) override
        {
            events.push_back({1, path, 0u, std::vector<uint8_t>(data, data + size), std::this_thread::get_id()});
        }
        void WriteRegisterRaw(uint8_t addr, uint64_t value) override
        {
            events.push_back({2, addr, value, {}, std::this_thread::get_id()});
        }
        void Submit(const GSPrimitiveBatch &) override {}
        void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override {}
        void BeginTransfer(const GSTransferCommand &) override {}
        void UploadImage(const uint8_t *, uint32_t) override {}
        void Flush() override { events.push_back({4, 0u, 0u, {}, std::this_thread::get_id()}); }
        void TextureFlush() override {}
        void Sync(GSSyncReason) override {}
        PresentationFrame Present(const GSPresentationRequest &) override { return {}; }
        bool ClearFramebuffer(const GSContext &, uint32_t) override { return false; }
        uint32_t ConsumeLocalToHostBytes(uint8_t *, uint32_t) override { return static_cast<uint32_t>(events.size()); }
        uint32_t ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const override { return 0u; }
        void WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override {}
        void SnapshotVram(std::vector<uint8_t> &) const override {}
        GSTransferSnapshot GetTransferSnapshot() const override { return {}; }
        void VBlank(const GSPresentationRequest &request) override
        {
            events.push_back({3, request.field, request.vsyncTick, {}, std::this_thread::get_id()});
        }
    };

    // MKSM: a cooked backend that records its calls (patch 0114): op 1 primitive (its first vertex's x), 2 upload,
    // 3 CLUT load, 4 vertical blank, 5 VRAM write; ReadVram returns how many calls it has seen
    class RecordingCookedBackend final : public GSRasterBackend
    {
    public:
        struct Event
        {
            int op = 0;
            uint32_t value = 0;
            std::vector<uint8_t> data;
            std::thread::id thread;
        };
        std::vector<Event> events;
        void Initialize(uint8_t *, uint32_t) override { initThread = std::this_thread::get_id(); }
        void Reset() override {}
        void Submit(const GSPrimitiveBatch &batch) override
        {
            events.push_back({1, static_cast<uint32_t>(batch.vertices[0].x), {}, std::this_thread::get_id()});
        }
        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &) override
        {
            events.push_back({3, tex0.cbp, {}, std::this_thread::get_id()});
        }
        void BeginTransfer(const GSTransferCommand &) override {}
        void UploadImage(const uint8_t *data, uint32_t size) override
        {
            events.push_back({2, size, std::vector<uint8_t>(data, data + size), std::this_thread::get_id()});
        }
        void Flush() override {}
        void TextureFlush() override {}
        void Sync(GSSyncReason) override {}
        PresentationFrame Present(const GSPresentationRequest &) override { return {}; }
        bool ClearFramebuffer(const GSContext &, uint32_t) override { return true; }
        uint32_t ConsumeLocalToHostBytes(uint8_t *, uint32_t) override { return 0u; }
        uint32_t ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const override
        {
            readThread = std::this_thread::get_id();
            return static_cast<uint32_t>(events.size());
        }
        void WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t value) override
        {
            events.push_back({5, value, {}, std::this_thread::get_id()});
        }
        void SnapshotVram(std::vector<uint8_t> &) const override {}
        GSTransferSnapshot GetTransferSnapshot() const override { return {}; }
        void VBlank(const GSPresentationRequest &request) override
        {
            events.push_back({4, request.field, {}, std::this_thread::get_id()});
        }
        void DisplayChanged(const GSPresentationRequest &request) override // MKSM: patch 0119
        {
            events.push_back({6, static_cast<uint32_t>(request.dispfb1), {}, std::this_thread::get_id()});
        }
        std::thread::id initThread;
        mutable std::thread::id readThread;
    };
}

void register_ps2_gs_tests()
{
    MiniTest::Case("PS2GS", [](TestCase &tc)
    {
        tc.Run("a store to DISPFB1 or DISPFB2 is handed on as a flip; the other display registers are not (patch 0119)",
               [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");
            int flips = 0;
            mem.setGsDisplayWritten([&flips] { ++flips; });
            mem.write64(0x12000070u, 0x1400u); // DISPFB1
            t.Equals(flips, 1, "DISPFB1, 64 bits");
            mem.write64(0x12000080u, 0x1BF9FF0183227Cull); // DISPLAY1
            mem.write64(0x12000000u, 1u);                 // PMODE
            mem.write64(0x12001000u, 0u);                 // CSR
            t.Equals(flips, 1, "DISPLAY1, PMODE and CSR are not flips");
            mem.write32(0x12000090u, 0x1400u); // DISPFB2, low half
            t.Equals(flips, 2, "DISPFB2, 32 bits");
            t.Equals(static_cast<uint32_t>(mem.gs().dispfb2), 0x1400u, "the register holds the value when the flip is handed on");
        });

        tc.Run("GS CSR/IMR support coherent 64-bit and 32-bit access", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGsCsr = 0x12001000u;
            constexpr uint32_t kGsImr = 0x12001010u;

            const uint64_t csrPattern = 0xA1B2C3D4E5F60718ull;
            mem.write64(kGsCsr, csrPattern);
            t.Equals(mem.read64(kGsCsr), csrPattern, "64-bit CSR read should match prior 64-bit write");
            t.Equals(mem.read32(kGsCsr), static_cast<uint32_t>(csrPattern & 0xFFFFFFFFull), "CSR low dword read should match");
            t.Equals(mem.read32(kGsCsr + 4u), static_cast<uint32_t>(csrPattern >> 32), "CSR high dword read should match");

            mem.write32(kGsCsr, 0x11223344u);
            t.Equals(mem.read64(kGsCsr), 0xA1B2C3D411223344ull, "32-bit low write should preserve CSR high dword");

            mem.write32(kGsCsr + 4u, 0x55667788u);
            t.Equals(mem.read64(kGsCsr), 0x5566778811223344ull, "32-bit high write should preserve CSR low dword");

            const uint64_t imrPattern = 0x0123456789ABCDEFull;
            mem.write64(kGsImr, imrPattern);
            t.Equals(mem.read64(kGsImr), imrPattern, "IMR 64-bit read should match prior write");
            t.Equals(mem.read32(kGsImr), 0x89ABCDEFu, "IMR low dword should match");
            t.Equals(mem.read32(kGsImr + 4u), 0x01234567u, "IMR high dword should match");
        });

        tc.Run("unknown GS privileged offsets are no-op and read as zero", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kKnownBusdir = 0x12001040u;
            constexpr uint32_t kUnknown = 0x12001008u; // inside GS priv range, but not mapped by gsRegPtr.

            mem.write64(kKnownBusdir, 0xCAFEBABE12345678ull);
            const uint64_t before = mem.read64(kKnownBusdir);
            mem.write32(kUnknown, 0xDEADBEEFu);
            t.Equals(mem.read32(kUnknown), 0u, "unknown GS offset should read as zero");
            t.Equals(mem.read64(kKnownBusdir), before, "unknown GS writes should not corrupt mapped GS registers");
        });

        tc.Run("GS writeIORegister increments GS write counter", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGsPmode = 0x12000000u;
            constexpr uint32_t kGsImr = 0x12001010u;

            const uint64_t countBefore = mem.gsWriteCount();
            t.IsTrue(mem.writeIORegister(kGsPmode, 0x11u), "writeIORegister PMODE should succeed");
            t.IsTrue(mem.writeIORegister(kGsImr, 0x22u), "writeIORegister IMR should succeed");
            t.Equals(mem.gsWriteCount(), countBefore + 2ull, "GS IO writes should increment GS write counter");

            t.Equals(mem.readIORegister(kGsPmode), 0x11u, "writeIORegister PMODE value should be readable");
            t.Equals(mem.readIORegister(kGsImr), 0x22u, "writeIORegister IMR value should be readable");
        });

        tc.Run("GsPutIMR and GsGetIMR roundtrip old and new values", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            runtime.memory().gs().imr = 0xAAAABBBBCCCCDDDDull;

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            setRegU64(ctx, 4, 0x3333444411112222ull);
            GsPutIMR(rdram.data(), &ctx, &runtime);

            const uint64_t oldImr = getReturnU64(ctx);
            t.Equals(oldImr, 0xAAAABBBBCCCCDDDDull, "GsPutIMR should return previous IMR");
            t.Equals(runtime.memory().gs().imr, 0x3333444411112222ull, "GsPutIMR should update GS IMR");

            std::memset(&ctx, 0, sizeof(ctx));
            GsGetIMR(rdram.data(), &ctx, &runtime);
            const uint64_t currentImr = getReturnU64(ctx);
            t.Equals(currentImr, 0x3333444411112222ull, "GsGetIMR should return current GS IMR");
        });

        tc.Run("GsSetCrt updates SMODE2 for host presentation mode", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};
            setRegU32(ctx, 4, 1u); // interlaced
            setRegU32(ctx, 5, 0u); // NTSC
            setRegU32(ctx, 6, 0u); // field mode

            runtime.memory().gs().pmode = 0u;
            runtime.memory().gs().smode2 = 0u;
            GsSetCrt(rdram.data(), &ctx, &runtime);

            t.Equals(runtime.memory().gs().smode2, 0x1ull,
                     "GsSetCrt should publish interlaced field mode through SMODE2");
            t.Equals(runtime.memory().gs().pmode & 0x3ull, 0x1ull,
                     "GsSetCrt should leave CRT1 enabled for presentation");
            t.Equals(getRegU32Test(ctx, 2), 0u,
                     "GsSetCrt should return success");
        });

        tc.Run("sceGsSetDefDBuffDc seeds display envs and swap applies the selected page", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x4000u;
            constexpr uint32_t kDispEnvSize = 40u;
            constexpr uint32_t kDBuffSize = 0x330u;
            constexpr uint32_t kDispFbOffset = 16u;
            constexpr uint32_t kDisplayOffset = 24u;
            constexpr uint32_t kDraw01Offset = 0x60u;
            constexpr uint32_t kFrame1Offset = kDraw01Offset + 0x00u;
            constexpr uint32_t kFrame1AddrOffset = kDraw01Offset + 0x08u;
            constexpr uint32_t kXYOffset1Offset = kDraw01Offset + 0x20u;
            constexpr uint32_t kXYOffset1AddrOffset = kDraw01Offset + 0x28u;

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            std::memset(rdram.data() + kEnvAddr, 0xCD, kDBuffSize);
            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            uint64_t dispfb0 = 0u;
            uint64_t display0 = 0u;
            uint64_t frame10 = 0u;
            uint64_t frame10Addr = 0u;
            uint64_t xyoffset10 = 0u;
            uint64_t xyoffset10Addr = 0u;
            std::memcpy(&dispfb0, rdram.data() + kEnvAddr + kDispFbOffset, sizeof(dispfb0));
            std::memcpy(&display0, rdram.data() + kEnvAddr + kDisplayOffset, sizeof(display0));
            std::memcpy(&frame10, rdram.data() + kEnvAddr + kFrame1Offset, sizeof(frame10));
            std::memcpy(&frame10Addr, rdram.data() + kEnvAddr + kFrame1AddrOffset, sizeof(frame10Addr));
            std::memcpy(&xyoffset10, rdram.data() + kEnvAddr + kXYOffset1Offset, sizeof(xyoffset10));
            std::memcpy(&xyoffset10Addr, rdram.data() + kEnvAddr + kXYOffset1AddrOffset, sizeof(xyoffset10Addr));

            t.Equals((dispfb0 >> 9) & 0x3Fu, 10ull, "dbuff display env should seed FBW from width");
            // MKSM: libgraph's DISPLAY (upstream's feature/performance-patch-1 expectations): output clocks and raster lines.
            t.Equals((display0 >> 23) & 0x0Full, 3ull, "NTSC should use four output clocks per pixel");
            t.Equals((display0 >> 32) & 0x0FFFull, 2559ull, "DW is measured in output clocks, not framebuffer pixels");
            t.Equals((display0 >> 44) & 0x07FFull, 895ull, "interlaced frame mode should double the supplied height");
            t.Equals((frame10 >> 16) & 0x3Full, 10ull, "dbuff draw env should seed FRAME FBW from width");
            t.Equals(frame10Addr, 0x4Cull, "dbuff draw env should seed FRAME_1 register id");
            t.Equals(xyoffset10 & 0xFFFFull, 0x6C00ull, "dbuff draw env should seed OFX in 12.4 fixed point");
            t.Equals((xyoffset10 >> 32) & 0xFFFFull, 0x7200ull, "dbuff draw env should seed OFY in 12.4 fixed point");
            t.Equals(xyoffset10Addr, 0x18ull, "dbuff draw env should seed XYOFFSET_1 register id");

            dispfb0 = (dispfb0 & ~0x1FFull) | 150ull;
            std::memcpy(rdram.data() + kEnvAddr + kDispFbOffset, &dispfb0, sizeof(dispfb0));

            uint64_t dispfb1 = dispfb0;
            dispfb1 = (dispfb1 & ~0x1FFull) | 151ull;
            std::memcpy(rdram.data() + kEnvAddr + kDispEnvSize + kDispFbOffset, &dispfb1, sizeof(dispfb1));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 1u);
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);

            t.Equals(runtime.memory().gs().dispfb1 & 0x1FFull, 151ull,
                     "sceGsSwapDBuffDc should program GS to the selected display page");
            t.Equals((runtime.memory().gs().display1 >> 32) & 0x0FFFull, 2559ull,
                     "sceGsSwapDBuffDc should preserve the display width from the seeded env");
        });

        // MKSM: libgraph's display modes. sceGsResetGraph sets SMODE1 for the video mode (a GS emulation that models the CRTC,
        // paraLLEl-GS, reads the mode from it) and the display registers directly; sceGsSetDefDBuff fills DISPLAY in output
        // clocks and raster lines as libgraph does; the CPU backend shows half of DH's lines per field in interlaced frame
        // mode, so a game's 640x256 PAL fields are still presented at their own height.
        tc.Run("libgraph's PAL display modes: SMODE1, DISPLAY in clocks and lines, a field's height", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            GSRegisters &regs = runtime.memory().gs();

            R5900Context reset{};
            setRegU32(reset, 4, 0u); // mode
            setRegU32(reset, 5, 1u); // interlaced
            setRegU32(reset, 6, 3u); // PAL
            setRegU32(reset, 7, 1u); // frame mode (FFMD)
            ps2_stubs::sceGsResetGraph(rdram.data(), &reset, &runtime);
            t.Equals((regs.smode1 >> 13) & 3ull, 3ull, "SMODE1.CMOD should be PAL");
            t.Equals((regs.smode1 >> 3) & 127ull, 32ull, "SMODE1.LC should be the analog line count");
            t.Equals(regs.smode2, 3ull, "SMODE2 should be interlaced frame mode");
            t.Equals((regs.display1 >> 44) & 0x07FFull, 511ull, "the reset display should be a full PAL frame");

            constexpr uint32_t kEnvAddr = 0x6000u;
            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);   // PSMCT32
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 256u); // one field
            ps2_stubs::sceGsSetDefDBuff(rdram.data(), &ctx, &runtime);
            uint64_t display = 0u;
            std::memcpy(&display, rdram.data() + kEnvAddr + 24u, sizeof(display)); // disp[0].display
            t.Equals(display & 0x0FFFull, 656ull, "DX should be where a PAL picture starts");
            t.Equals((display >> 12) & 0x07FFull, 72ull, "DY should count the lines of both fields");
            t.Equals((display >> 23) & 0x0Full, 3ull, "640 pixels should span 2560 clocks (MAGH 3)");
            t.Equals((display >> 32) & 0x0FFFull, 2559ull, "DW should count output clocks");
            t.Equals((display >> 44) & 0x07FFull, 511ull, "DH should count the lines of both fields");

            // The CPU backend presents one field at its own height.
            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            GSRegisters priv{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &priv);
            for (uint32_t i = 0; i < 640u * 256u; ++i)
                vram[i * 4u] = 0x40u; // something to show in the 640x256 PSMCT32 buffer at FBP 0
            priv.pmode = 0x66u; // read circuit 2
            priv.smode2 = 3u;
            priv.dispfb2 = makeDispFb(0u, 10u, 0u, 0u, 0u);
            priv.display2 = display;
            gs.setFieldBlending(false);
            gs.latchHostPresentationFrame();
            std::vector<uint8_t> pixels;
            uint32_t width = 0u, height = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(pixels, width, height), "the field should be presented");
            t.Equals(width, 640u, "the field's width is DW in pixels");
            t.Equals(height, 256u, "a field shows half of DH's lines in interlaced frame mode");
        });

        tc.Run("sceGsSetDefDBuffDc seeds a clear packet and swap clears the draw buffer", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x5000u;
            constexpr uint32_t kDBuffSize = 0x330u;
            constexpr uint32_t kClear0Offset = 0x160u;
            constexpr uint32_t kTestAAddrOffset = kClear0Offset + 0x08u;
            constexpr uint32_t kPrimAddrOffset = kClear0Offset + 0x18u;
            constexpr uint32_t kRgbaqOffset = kClear0Offset + 0x20u;
            constexpr uint32_t kRgbaqAddrOffset = kClear0Offset + 0x28u;
            constexpr uint32_t kXyz2AAddrOffset = kClear0Offset + 0x38u;
            constexpr uint32_t kXyz2BAddrOffset = kClear0Offset + 0x48u;
            constexpr uint32_t kTestBAddrOffset = kClear0Offset + 0x58u;
            constexpr uint32_t kClearColor = 0x80402010u;
            constexpr uint32_t kStackAddr = 0x900u;
            const uint32_t kZTest = 2u;
            const uint32_t kEnableClear = 1u;

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            setRegU32(ctx, 29, kStackAddr);
            std::memset(rdram.data() + kEnvAddr, 0xCD, kDBuffSize);
            std::memcpy(rdram.data() + kStackAddr + 16u, &kZTest, sizeof(kZTest));
            std::memcpy(rdram.data() + kStackAddr + 24u, &kEnableClear, sizeof(kEnableClear));
            std::memset(runtime.memory().getGSVRAM(), 0xAB, 16u);
            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            uint64_t testAAddr = 0u;
            uint64_t primAddr = 0u;
            uint64_t rgbaqAddr = 0u;
            uint64_t xyz2AAddr = 0u;
            uint64_t xyz2BAddr = 0u;
            uint64_t testBAddr = 0u;
            std::memcpy(&testAAddr, rdram.data() + kEnvAddr + kTestAAddrOffset, sizeof(testAAddr));
            std::memcpy(&primAddr, rdram.data() + kEnvAddr + kPrimAddrOffset, sizeof(primAddr));
            std::memcpy(&rgbaqAddr, rdram.data() + kEnvAddr + kRgbaqAddrOffset, sizeof(rgbaqAddr));
            std::memcpy(&xyz2AAddr, rdram.data() + kEnvAddr + kXyz2AAddrOffset, sizeof(xyz2AAddr));
            std::memcpy(&xyz2BAddr, rdram.data() + kEnvAddr + kXyz2BAddrOffset, sizeof(xyz2BAddr));
            std::memcpy(&testBAddr, rdram.data() + kEnvAddr + kTestBAddrOffset, sizeof(testBAddr));

            t.Equals(testAAddr, 0x47ull, "dbuff clear packet should program TEST_1 before clearing");
            t.Equals(primAddr, 0x00ull, "dbuff clear packet should program PRIM before clearing");
            t.Equals(rgbaqAddr, 0x01ull, "dbuff clear packet should expose RGBAQ for runtime color updates");
            t.Equals(xyz2AAddr, 0x05ull, "dbuff clear packet should seed the first clear vertex as XYZ2");
            t.Equals(xyz2BAddr, 0x05ull, "dbuff clear packet should seed the second clear vertex as XYZ2");
            t.Equals(testBAddr, 0x47ull, "dbuff clear packet should restore TEST_1 after clearing");

            uint64_t rgbaq = static_cast<uint64_t>(kClearColor);
            std::memcpy(rdram.data() + kEnvAddr + kRgbaqOffset, &rgbaq, sizeof(rgbaq));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);

            uint32_t clearedPixel = 0u;
            std::memcpy(&clearedPixel, runtime.memory().getGSVRAM(), sizeof(clearedPixel));
            t.Equals(clearedPixel, kClearColor,
                     "sceGsSwapDBuffDc should execute the seeded clear packet against the active draw buffer");

            constexpr uint32_t kMidX = 320u;
            constexpr uint32_t kMidY = 200u;
            const uint32_t kMidOffset = ((kMidY * 640u) + kMidX) * 4u;
            uint32_t clearedMidPixel = 0u;
            std::memcpy(&clearedMidPixel, runtime.memory().getGSVRAM() + kMidOffset, sizeof(clearedMidPixel));
            t.Equals(clearedMidPixel, kClearColor,
                     "sceGsSwapDBuffDc should clear the interior of the active draw buffer, not just the first pixel");
        });

        tc.Run("sceGsSetDefDBuffDc accepts trailing args from the recompiler register ABI", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x5400u;
            constexpr uint32_t kDBuffSize = 0x330u;
            constexpr uint32_t kClear0Offset = 0x160u;
            constexpr uint32_t kRgbaqOffset = kClear0Offset + 0x20u;
            constexpr uint32_t kRgbaqAddrOffset = kClear0Offset + 0x28u;
            constexpr uint32_t kStackAddr = 0xA00u;
            constexpr uint32_t kClearColor = 0x40201008u;

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            setRegU32(ctx, 8, 2u);
            setRegU32(ctx, 9, 58u);
            setRegU32(ctx, 10, 1u);
            setRegU32(ctx, 29, kStackAddr);
            std::memset(rdram.data() + kEnvAddr, 0xCD, kDBuffSize);
            std::memset(runtime.memory().getGSVRAM(), 0xAB, 16u);

            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            uint64_t rgbaqAddr = 0u;
            std::memcpy(&rgbaqAddr, rdram.data() + kEnvAddr + kRgbaqAddrOffset, sizeof(rgbaqAddr));
            t.Equals(rgbaqAddr, 0x01ull,
                     "sceGsSetDefDBuffDc should seed the clear packet when trailing args arrive in t0-t2");

            const uint64_t rgbaq = static_cast<uint64_t>(kClearColor);
            std::memcpy(rdram.data() + kEnvAddr + kRgbaqOffset, &rgbaq, sizeof(rgbaq));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);

            uint32_t clearedPixel = 0u;
            std::memcpy(&clearedPixel, runtime.memory().getGSVRAM(), sizeof(clearedPixel));
            t.Equals(clearedPixel, kClearColor,
                     "sceGsSwapDBuffDc should honor a clear packet seeded from register-based trailing args");
        });

        tc.Run("clearFramebufferContext clears the requested context even if another context is active", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kCtx0Color = 0x11223344u;
            constexpr uint32_t kCtx1Sentinel = 0xAABBCCDDu;

            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16)); // FBP=0, FBW=1, PSMCT32
            gs.writeRegister(GS_REG_SCISSOR_1, (0ull << 0) | (0ull << 16) | (1ull << 32) | (1ull << 48));
            gs.writeRegister(GS_REG_FRAME_2, 150ull | (1ull << 16));
            gs.writeRegister(GS_REG_SCISSOR_2, (0ull << 0) | (0ull << 16) | (1ull << 32) | (1ull << 48));
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 9));

            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 1u, kCtx1Sentinel);

            t.IsTrue(gs.clearFramebufferContext(0u, kCtx0Color),
                     "context-targeted clear should succeed for a configured CT32 framebuffer");

            const uint32_t ctx0Pixel = readReferenceFramePSMCT32Pixel(vram, 0u, 1u, 0u, 1u);
            t.Equals(ctx0Pixel, kCtx0Color,
                     "context-targeted clear should write the requested context even when PRIM.ctxt points elsewhere");

            const uint32_t ctx1Pixel = readReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 1u);
            t.Equals(ctx1Pixel, kCtx1Sentinel,
                     "context-targeted clear should leave the other context framebuffer untouched");
        });

        tc.Run("XYZ3 culls a triangle strip primitive without desynchronizing the vertex queue", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kColor = 0xFF0000FFu;
            constexpr uint64_t kFrame =
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (6ull << 16) |
                (6ull << 48);

            auto xyz = [](uint32_t x, uint32_t y) -> uint64_t
            {
                return static_cast<uint64_t>(x * 16u) |
                       (static_cast<uint64_t>(y * 16u) << 16);
            };

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_TRISTRIP));
            gs.writeRegister(GS_REG_RGBAQ, kColor);

            // ABC is rejected by XYZ3. D must then draw BCD, not stale ABC.
            gs.writeRegister(GS_REG_XYZ2, xyz(0u, 0u));
            gs.writeRegister(GS_REG_XYZ2, xyz(6u, 0u));
            gs.writeRegister(GS_REG_XYZ3, xyz(0u, 6u));
            gs.writeRegister(GS_REG_XYZ2, xyz(6u, 6u));

            t.Equals(readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u), 0u,
                     "XYZ3 should suppress the completed ABC triangle");
            t.Equals(readReferencePSMCT32Pixel(vram, 0u, 1u, 4u, 4u), kColor,
                     "the next XYZ2 should draw BCD from the advanced strip queue");
        });

        tc.Run("GS fog blends the shaded color toward FOGCOL before framebuffer blending", [](TestCase &t)
        {
            auto renderFoggedPoint = [](bool fogEnabled, uint8_t fog, uint32_t fogColor = 0u) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint64_t kFrame =
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);
                constexpr uint64_t kWhite = 0x80FFFFFFull;

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_FOGCOL, fogColor);
                gs.writeRegister(
                    GS_REG_PRIM,
                    static_cast<uint64_t>(GS_PRIM_POINT) |
                        (static_cast<uint64_t>(fogEnabled ? 1u : 0u) << 5));
                gs.writeRegister(GS_REG_RGBAQ, kWhite);
                gs.writeRegister(GS_REG_FOG, static_cast<uint64_t>(fog) << 56);
                gs.writeRegister(GS_REG_XYZ2, 0ull);

                return readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            };

            t.Equals(renderFoggedPoint(false, 0x80u), 0x80FFFFFFu,
                     "FOG and FOGCOL must not affect primitives with FGE disabled");
            t.Equals(renderFoggedPoint(true, 0x80u), 0x807F7F7Fu,
                     "F=0x80 over black FOGCOL should halve the point RGB and preserve alpha");
            t.Equals(renderFoggedPoint(true, 0x00u), 0x80000000u,
                     "F=0 should replace the point RGB with black FOGCOL");
            t.Equals(renderFoggedPoint(true, 0x00u, 0x00302010u), 0x802F1F0Fu,
                     "F=0 should replace point RGB with the programmed FOGCOL");
        });

        tc.Run("PRMODE supplies primitive attributes while PRMODECONT AC is clear", [](TestCase &t)
        {
            auto renderPoint = [](bool usePrmodeAttributes) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint64_t kFrame =
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_FOGCOL, 0ull);
                gs.writeRegister(GS_REG_RGBAQ, 0x80FFFFFFull);
                gs.writeRegister(GS_REG_FOG, 0ull);
                gs.writeRegister(GS_REG_PRMODE, 1ull << 5);
                gs.writeRegister(GS_REG_PRMODECONT, usePrmodeAttributes ? 0ull : 1ull);

                // FGE is clear in PRIM. AC decides whether that clear bit or
                // PRMODE's set bit supplies the effective fog enable.
                gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
                gs.writeRegister(GS_REG_XYZ2, 0ull);

                return readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            };

            t.Equals(renderPoint(true), 0x80000000u,
                     "AC=0 should retain FGE from PRMODE across a PRIM write");
            t.Equals(renderPoint(false), 0x80FFFFFFu,
                     "AC=1 should source FGE from PRIM instead of PRMODE");
        });

        tc.Run("PABE bypasses alpha blend for low-alpha source pixels", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16)); // FBW=1, PSMCT32, FBP=0
            gs.writeRegister(GS_REG_ZBUF_1, (1ull << 32));
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0x6000000064ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 6));

            const uint32_t dstWhite = 0xFFFFFFFFu;
            std::memcpy(vram.data(), &dstWhite, sizeof(dstWhite));

            gs.writeRegister(GS_REG_PABE, 0ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01000000ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t blendedPixel = 0u;
            std::memcpy(&blendedPixel, vram.data(), sizeof(blendedPixel));
            t.Equals(blendedPixel, 0x013F3F3Fu,
                     "without PABE, low-alpha fullscreen copies should still apply ALPHA blending");

            std::memcpy(vram.data(), &dstWhite, sizeof(dstWhite));

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 6));
            gs.writeRegister(GS_REG_PABE, 1ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01000000ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pabeBypassedPixel = 0u;
            std::memcpy(&pabeBypassedPixel, vram.data(), sizeof(pabeBypassedPixel));
            t.Equals(pabeBypassedPixel, 0x01000000u,
                     "with PABE enabled, low-alpha source pixels should bypass ALPHA blending and overwrite the destination");

            std::memcpy(vram.data(), &dstWhite, sizeof(dstWhite));

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 6));
            gs.writeRegister(GS_REG_PABE, 1ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x80000000ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t highAlphaPixel = 0u;
            std::memcpy(&highAlphaPixel, vram.data(), sizeof(highAlphaPixel));
            t.Equals(highAlphaPixel, 0x803F3F3Fu,
                     "with PABE enabled, high-alpha source pixels should still use the configured ALPHA blend");
        });

        tc.Run("FBA forces the framebuffer alpha high bit on CT32 writes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16));
            gs.writeRegister(GS_REG_ZBUF_1, (1ull) << 32);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
            gs.writeRegister(GS_REG_FBA_1, 0ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01112233ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelWithoutFba = 0u;
            std::memcpy(&pixelWithoutFba, vram.data(), sizeof(pixelWithoutFba));
            t.Equals(pixelWithoutFba, 0x01112233u,
                     "without FBA, CT32 writes should preserve the source alpha byte");

            std::memset(vram.data(), 0, sizeof(uint32_t));

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
            gs.writeRegister(GS_REG_FBA_1, 1ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01112233ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelWithFba = 0u;
            std::memcpy(&pixelWithFba, vram.data(), sizeof(pixelWithFba));
            t.Equals(pixelWithFba, 0x81112233u,
                     "with FBA enabled, CT32 writes should force the framebuffer alpha high bit");
        });

        tc.Run("CT32 raster writes alias cleanly into later CT32 texture sampling", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint64_t kFrame1 =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf1 = (1ull << 32);
            constexpr uint64_t kScissor1 =
                (0ull << 0) |
                (1ull << 16) |
                (0ull << 32) |
                (1ull << 48);
            constexpr uint64_t kFrame2 =
                (150ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf2 = (1ull << 32);
            constexpr uint64_t kScissor2 = 0ull;
            constexpr uint64_t kTex0_2 =
                (0ull << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (1ull << 30) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPointPrim = static_cast<uint64_t>(GS_PRIM_POINT);
            constexpr uint64_t kCopyPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kSourceColor = 0x80665544ull;
            constexpr uint64_t kPointXyz =
                (0ull << 0) |
                (16ull << 16);
            constexpr uint64_t kUvRow1 =
                (0ull << 0) |
                (16ull << 16);

            gs.writeRegister(GS_REG_FRAME_1, kFrame1);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf1);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor1);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, kPointPrim);
            gs.writeRegister(GS_REG_RGBAQ, kSourceColor);
            gs.writeRegister(GS_REG_XYZ2, kPointXyz);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_ZBUF_2, kZbuf2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, 0ull);
            gs.writeRegister(GS_REG_TEST_2, 0x30000ull);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kCopyPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUvRow1);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, kUvRow1);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            const uint32_t dstPixel = readReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 0u);
            t.Equals(dstPixel, static_cast<uint32_t>(kSourceColor),
                     "CT32 primitives should land in the same local-memory layout that later CT32 texture sampling expects");
        });

        tc.Run("FST sprite 1:1 CT32 copies preserve source texels at the right and bottom edges", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrame =
                (150ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (3ull << 16) |
                (0ull << 32) |
                (3ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (2ull << 26) |
                (2ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint64_t kXyz0 = 0ull;
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(4u << 4) << 0) |
                (static_cast<uint64_t>(4u << 4) << 16);
            constexpr uint64_t kUv0 = 0ull;
            constexpr uint64_t kUv1 =
                ((4ull * 16ull) << 0) |
                ((4ull * 16ull) << 16);
            constexpr uint32_t kSourcePixels[4] = {
                0x800000FFu,
                0x8000FF00u,
                0x80FF0000u,
                0x80FFFFFFu,
            };

            for (uint32_t y = 0u; y < 4u; ++y)
            {
                for (uint32_t x = 0u; x < 4u; ++x)
                {
                    writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, x, y, kSourcePixels[x]);
                }
            }

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEX1_1, 0ull);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            for (uint32_t y = 0u; y < 4u; ++y)
            {
                for (uint32_t x = 0u; x < 4u; ++x)
                {
                    const uint32_t pixel = readReferenceFramePSMCT32Pixel(vram, 150u, 1u, x, y);
                    t.Equals(pixel, kSourcePixels[x],
                             "1:1 FST sprite copies should preserve each source texel without off-by-one edge skew");
                }
            }
        });

        tc.Run("fullscreen display copy tracks the preferred presentation source frame", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint64_t kFrame2 =
                150ull |
                (10ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kScissor2 =
                (0ull << 0) |
                (639ull << 16) |
                (0ull << 32) |
                (479ull << 48);
            constexpr uint64_t kXYOffset2 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 32);
            constexpr uint64_t kAlpha2 = 0x6000000064ull;
            constexpr uint64_t kTest2 = 0x30000ull;
            constexpr uint64_t kTex0_2 =
                (0ull << 0) |
                (10ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (10ull << 26) |
                (9ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrimCopy =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 6) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kXyz0 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(2368u << 4) << 0) |
                (static_cast<uint64_t>(2288u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kUv0 =
                (8ull << 0) |
                (8ull << 16);
            constexpr uint64_t kUv1 =
                ((8ull + (640ull * 16ull)) << 0) |
                ((8ull + (480ull * 16ull)) << 16);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, kXYOffset2);
            gs.writeRegister(GS_REG_ALPHA_2, kAlpha2);
            gs.writeRegister(GS_REG_TEST_2, kTest2);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kPrimCopy);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            GSFrameReg preferredSource{};
            uint32_t preferredDestFbp = 0u;
            t.IsTrue(gs.getPreferredDisplaySource(preferredSource, preferredDestFbp),
                     "fullscreen display-copy sprites should record their source frame for host presentation");
            t.Equals(preferredDestFbp, 150u,
                     "preferred presentation tracking should target the copied display page");
            t.Equals(preferredSource.fbp, 0u,
                     "preferred presentation tracking should expose the copy source frame base");
            t.Equals(preferredSource.fbw, 10u,
                     "preferred presentation tracking should expose the copy source width");
            t.Equals(static_cast<uint32_t>(preferredSource.psm), static_cast<uint32_t>(GS_PSM_CT32),
                     "preferred presentation tracking should expose the copy source format");

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 9));
            gs.writeRegister(GS_REG_RGBAQ, 0xFFFFFFFFull);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);

            t.IsFalse(gs.getPreferredDisplaySource(preferredSource, preferredDestFbp),
                      "non-copy primitives that touch the display target should invalidate the preferred presentation source");
        });

        tc.Run("latched host presentation frame stays stable until the next latch", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kDisplayPixel = 0x00332211u;
            constexpr uint32_t kSourcePixel = 0x00665544u;
            constexpr uint32_t kUpdatedSourcePixel = 0x00998877u;
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kDisplayPixel);
            std::memcpy(vram.data() + 0u, &kSourcePixel, sizeof(kSourcePixel));

            constexpr uint64_t kFrame2 =
                150ull |
                (10ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf2 = (1ull << 32);
            constexpr uint64_t kScissor2 =
                (0ull << 0) |
                (639ull << 16) |
                (0ull << 32) |
                (479ull << 48);
            constexpr uint64_t kXYOffset2 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 32);
            constexpr uint64_t kAlpha2 = 0x6000000064ull;
            constexpr uint64_t kTest2 = 0x30000ull;
            constexpr uint64_t kTex0_2 =
                (0ull << 0) |
                (10ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (10ull << 26) |
                (9ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrimCopy =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 6) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kXyz0 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(2368u << 4) << 0) |
                (static_cast<uint64_t>(2288u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kUv0 =
                (8ull << 0) |
                (8ull << 16);
            constexpr uint64_t kUv1 =
                ((8ull + (640ull * 16ull)) << 0) |
                ((8ull + (480ull * 16ull)) << 16);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_ZBUF_2, kZbuf2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, kXYOffset2);
            gs.writeRegister(GS_REG_ALPHA_2, kAlpha2);
            gs.writeRegister(GS_REG_TEST_2, kTest2);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kPrimCopy);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            uint32_t sourceFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         &sourceFbp,
                                                         &usedPreferred),
                     "host presentation latch should produce a readable frame");
            t.Equals(displayFbp, 150u,
                     "latched host presentation should remember the selected display page");
            t.Equals(sourceFbp, 0u,
                     "latched host presentation should switch to the fullscreen copy source");
            t.IsTrue(usedPreferred,
                     "latched host presentation should record when it used the preferred copy source");
            t.Equals(latchedWidth, 640u,
                     "latched host presentation should preserve display width");
            t.Equals(latchedHeight, 448u,
                     "latched host presentation should preserve display height");
            t.Equals(static_cast<uint32_t>(latchedFrame[0]), 0x44u,
                     "latched host presentation should expose the source frame RGB data");
            t.Equals(static_cast<uint32_t>(latchedFrame[1]), 0x55u,
                     "latched host presentation should preserve the source frame green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[2]), 0x66u,
                     "latched host presentation should preserve the source frame blue channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[3]), 0xFFu,
                     "latched host presentation should normalize framebuffer alpha for host upload");

            std::memcpy(vram.data() + 0u, &kUpdatedSourcePixel, sizeof(kUpdatedSourcePixel));

            std::vector<uint8_t> staleFrame;
            uint32_t staleWidth = 0u;
            uint32_t staleHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(staleFrame, staleWidth, staleHeight),
                     "latched host presentation should remain readable without relatching");
            t.Equals(static_cast<uint32_t>(staleFrame[0]), 0x44u,
                     "latched host presentation should stay stable until the next latch");

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> refreshedFrame;
            uint32_t refreshedWidth = 0u;
            uint32_t refreshedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(refreshedFrame, refreshedWidth, refreshedHeight),
                     "latched host presentation should refresh after a new latch");
            t.Equals(static_cast<uint32_t>(refreshedFrame[0]), 0x77u,
                     "relatching should pick up the updated source frame contents");
        });

        tc.Run("latched host presentation frame is returned tightly packed for narrower display widths", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (1ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (63ull << 32) |
                (63ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kTopLeft = 0xFF332211u;
            constexpr uint32_t kTopRight = 0xFF665544u;
            constexpr uint32_t kBottomLeft = 0xFF998877u;
            constexpr uint32_t kBottomRight = 0xFFCCBBAAu;
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 0u, kTopLeft);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 1u, 0u, kTopRight);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 1u, kBottomLeft);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 1u, 1u, kBottomRight);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "latched host presentation should be readable for narrow display widths");
            t.Equals(latchedWidth, 64u,
                     "latched host presentation should preserve the decoded display width");
            t.Equals(latchedHeight, 64u,
                     "latched host presentation should preserve the decoded display height");
            t.Equals(static_cast<uint32_t>(latchedFrame.size()), 64u * 64u * 4u,
                     "latched host presentation should return a tightly packed RGBA buffer");

            uint32_t pixel = 0u;
            std::memcpy(&pixel, latchedFrame.data() + 0u, sizeof(pixel));
            t.Equals(pixel, kTopLeft,
                     "latched host presentation should keep the first row intact");
            std::memcpy(&pixel, latchedFrame.data() + 4u, sizeof(pixel));
            t.Equals(pixel, kTopRight,
                     "latched host presentation should pack the first row contiguously");
            std::memcpy(&pixel, latchedFrame.data() + (64u * 4u), sizeof(pixel));
            t.Equals(pixel, kBottomLeft,
                     "latched host presentation should start the second row immediately after the first");
            std::memcpy(&pixel, latchedFrame.data() + (64u * 4u) + 4u, sizeof(pixel));
            t.Equals(pixel, kBottomRight,
                     "latched host presentation should preserve subsequent rows without the internal 640-pixel stride");
        });

        tc.Run("latched host presentation reads preferred CT32 source with GS swizzle", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kSourceTbp0 = 64u;
            constexpr uint32_t kSourcePixelRow1 = 0x00665544u;
            constexpr uint32_t kDisplayPixelRow1 = 0x00CCBBAAu;
            const uint32_t swizzledSourceOff = GSPSMCT32::addrPSMCT32(kSourceTbp0, 10u, 0u, 1u);
            std::memcpy(vram.data() + swizzledSourceOff, &kSourcePixelRow1, sizeof(kSourcePixelRow1));
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 1u, kDisplayPixelRow1);

            constexpr uint64_t kFrame2 =
                150ull |
                (10ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf2 = (static_cast<uint64_t>(1) << 32);
            constexpr uint64_t kScissor2 =
                (0ull << 0) |
                (639ull << 16) |
                (0ull << 32) |
                (479ull << 48);
            constexpr uint64_t kXYOffset2 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 32);
            constexpr uint64_t kAlpha2 = 0x6000000064ull;
            constexpr uint64_t kTest2 = 0x30000ull;
            constexpr uint64_t kTex0_2 =
                (static_cast<uint64_t>(kSourceTbp0) << 0) |
                (10ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (10ull << 26) |
                (9ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrimCopy =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 6) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kXyz0 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(2368u << 4) << 0) |
                (static_cast<uint64_t>(2288u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kUv0 =
                (8ull << 0) |
                (8ull << 16);
            constexpr uint64_t kUv1 =
                ((8ull + (640ull * 16ull)) << 0) |
                ((8ull + (480ull * 16ull)) << 16);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_ZBUF_2, kZbuf2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, kXYOffset2);
            gs.writeRegister(GS_REG_ALPHA_2, kAlpha2);
            gs.writeRegister(GS_REG_TEST_2, kTest2);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kPrimCopy);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            uint32_t sourceFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         &sourceFbp,
                                                         &usedPreferred),
                     "preferred-source presentation should produce a host frame");
            t.IsTrue(usedPreferred,
                     "preferred-source presentation should use the fullscreen copy source");
            t.Equals(displayFbp, 150u,
                     "preferred-source presentation should still target the display page");
            t.Equals(sourceFbp, kSourceTbp0,
                     "preferred-source presentation should report the CT32 source frame");

            const size_t row1Off = 640u * 4u;
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 0u]), 0x44u,
                     "preferred-source presentation should read row 1 red from the swizzled CT32 source");
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 1u]), 0x55u,
                     "preferred-source presentation should read row 1 green from the swizzled CT32 source");
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 2u]), 0x66u,
                     "preferred-source presentation should read row 1 blue from the swizzled CT32 source");
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 3u]), 0xFFu,
                     "preferred-source presentation should normalize row 1 alpha for the host frame");
        });

        tc.Run("latched host presentation reads direct CT32 display frames with GS swizzle", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kRow1Pixel =
                0x44u |
                (0x55u << 8) |
                (0x66u << 16) |
                (0x77u << 24);
            constexpr uint32_t kLinearGarbageRow1 =
                0xAAu |
                (0xBBu << 8) |
                (0xCCu << 16) |
                (0xDDu << 24);
            constexpr size_t kHostRow1Off = 640u * 4u;

            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 1u, kRow1Pixel);
            std::memcpy(vram.data() + (150u * 8192u) + kHostRow1Off, &kLinearGarbageRow1, sizeof(kLinearGarbageRow1));

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         nullptr,
                                                         &usedPreferred),
                     "direct CT32 display presentation should produce a host frame");
            t.Equals(displayFbp, 150u,
                     "direct CT32 presentation should report the active display page");
            t.IsFalse(usedPreferred,
                      "direct CT32 presentation should not claim it used a preferred copy source");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 0u]), 0x44u,
                     "direct CT32 presentation should read row 1 red from the GS-swizzled display page");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 1u]), 0x55u,
                     "direct CT32 presentation should read row 1 green from the GS-swizzled display page");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 2u]), 0x66u,
                     "direct CT32 presentation should read row 1 blue from the GS-swizzled display page");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 3u]), 0xFFu,
                     "direct CT32 presentation should normalize row 1 alpha for the host frame");
        });

        tc.Run("latched host presentation merges both enabled PMODE circuits", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x8007ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);
            regs.dispfb2 =
                0ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display2 = regs.display1;

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kCircuit1Pixel =
                200u |
                (0u << 8) |
                (0u << 16) |
                (64u << 24);
            constexpr uint32_t kCircuit2Pixel =
                0u |
                (0u << 8) |
                (200u << 16) |
                (255u << 24);

            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kCircuit1Pixel);
            std::memcpy(vram.data(), &kCircuit2Pixel, sizeof(kCircuit2Pixel));

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         nullptr,
                                                         &usedPreferred),
                     "dual-circuit PMODE presentation should produce a host frame");
            t.Equals(displayFbp, 150u,
                     "dual-circuit presentation should still report the primary display page");
            t.IsFalse(usedPreferred,
                      "dual-circuit PMODE presentation should not bypass the first circuit with the preferred-copy shortcut");
            t.Equals(latchedWidth, 640u,
                     "dual-circuit presentation should preserve the display width");
            t.Equals(latchedHeight, 448u,
                     "dual-circuit presentation should preserve the display height");
            t.Equals(static_cast<uint32_t>(latchedFrame[0]), 100u,
                     "dual-circuit presentation should blend the first circuit red channel over the second circuit");
            t.Equals(static_cast<uint32_t>(latchedFrame[1]), 0u,
                     "dual-circuit presentation should preserve a zero green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[2]), 100u,
                     "dual-circuit presentation should blend the second circuit blue channel under the first circuit");
            t.Equals(static_cast<uint32_t>(latchedFrame[3]), 0xFFu,
                     "dual-circuit presentation should normalize the final host alpha");
        });

        tc.Run("latched host presentation normalizes alpha for single-circuit display", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kPixel =
                0x22u |
                (0x44u << 8) |
                (0x66u << 16) |
                (0x01u << 24);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kPixel);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "single-circuit presentation should produce a host frame");
            t.Equals(static_cast<uint32_t>(latchedFrame[0]), 0x22u,
                     "single-circuit presentation should preserve the red channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[1]), 0x44u,
                     "single-circuit presentation should preserve the green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[2]), 0x66u,
                     "single-circuit presentation should preserve the blue channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[3]), 0xFFu,
                     "single-circuit presentation should upload an opaque host alpha");
        });

        tc.Run("latched host presentation preserves 480-line display height", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (479ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kLastRowPixel =
                0x12u |
                (0x34u << 8) |
                (0x56u << 16) |
                (0x78u << 24);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 479u, kLastRowPixel);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "480-line single-circuit presentation should produce a host frame");
            t.Equals(latchedWidth, 640u,
                     "480-line presentation should preserve the display width");
            t.Equals(latchedHeight, 480u,
                     "480-line presentation should preserve the full display height");

            const size_t lastRowOffset = static_cast<size_t>(479u) * 640u * 4u;
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 0u]), 0x12u,
                     "480-line presentation should keep the last row red channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 1u]), 0x34u,
                     "480-line presentation should keep the last row green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 2u]), 0x56u,
                     "480-line presentation should keep the last row blue channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 3u]), 0xFFu,
                     "single-circuit presentation should normalize the last row alpha");
        });

        tc.Run("latched host presentation line-doubles interlaced field output", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.smode2 = 0x0001ull; // interlaced, field mode
            regs.dispfb1 =
                0ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kLine0 = 0x000000FFu;
            constexpr uint32_t kLine1 = 0x0000FF00u;
            constexpr uint32_t kLine2 = 0x00FF0000u;
            constexpr uint32_t kLine3 = 0x00FFFF00u;
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 0u, kLine0);
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 1u, kLine1);
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 2u, kLine2);
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 3u, kLine3);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "interlaced field presentation should produce a host frame");
            t.Equals(latchedWidth, 640u,
                     "field presentation should preserve display width");
            t.Equals(latchedHeight, 448u,
                     "field presentation should preserve display height");

            auto pixelAtRow = [&](uint32_t row) -> uint32_t
            {
                const size_t off = static_cast<size_t>(row) * 640u * 4u;
                return static_cast<uint32_t>(latchedFrame[off + 0u]) |
                       (static_cast<uint32_t>(latchedFrame[off + 1u]) << 8) |
                       (static_cast<uint32_t>(latchedFrame[off + 2u]) << 16);
            };

            const uint32_t row0 = pixelAtRow(0u);
            const uint32_t row1 = pixelAtRow(1u);
            const uint32_t row2 = pixelAtRow(2u);
            const uint32_t row3 = pixelAtRow(3u);

            t.Equals(row0, row1,
                     "field presentation should duplicate the active field into the next scanline");
            t.Equals(row2, row3,
                     "field presentation should duplicate later field scanlines as well");
            t.IsTrue(row0 != row2,
                     "field presentation should still preserve different source content across field rows");
        });

        tc.Run("GIF PACKED A+D writes DISPFB1 and DISPLAY1 privileged registers", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(2u, GIF_FMT_PACKED, 1u, true));
            appendU64(packet, 0x0Eull); // REGS[0] = A+D

            const uint64_t dispfb1 = 0x0123456789ABCDEFull;
            const uint64_t display1 = 0x1111222233334444ull;
            appendU64(packet, dispfb1);
            appendU64(packet, 0x59ull); // DISPFB1
            appendU64(packet, display1);
            appendU64(packet, 0x5Aull); // DISPLAY1

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(regs.dispfb1, dispfb1, "A+D should write GS DISPFB1");
            t.Equals(regs.display1, display1, "A+D should write GS DISPLAY1");
        });

        tc.Run("GIF PACKED A+D writes DISPFB2 and DISPLAY2 privileged registers", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(2u, GIF_FMT_PACKED, 1u, true));
            appendU64(packet, 0x0Eull); // REGS[0] = A+D

            const uint64_t dispfb2 = 0x2222333344445555ull;
            const uint64_t display2 = 0x6666777788889999ull;
            appendU64(packet, dispfb2);
            appendU64(packet, 0x5Bull); // DISPFB2
            appendU64(packet, display2);
            appendU64(packet, 0x5Cull); // DISPLAY2

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(regs.dispfb2, dispfb2, "A+D should write GS DISPFB2");
            t.Equals(regs.display2, display2, "A+D should write GS DISPLAY2");
        });

        tc.Run("reserved PSM 0x3F uses null VRAM handlers", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0xA5u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            t.Equals(gs.ReadVram(0x3Fu, 0u, 1u, 0u, 0u), 0u,
                     "reserved PSM reads should use the null handler");

            gs.WriteVram(0x3Fu, 0u, 1u, 0u, 0u, 0x0005180Bu);
            t.Equals(static_cast<uint32_t>(vram[0]), 0xA5u,
                     "reserved PSM writes should leave VRAM unchanged");
        });

        tc.Run("PSMT4 address mapping matches GS manual layout", [](TestCase &t)
        {
            constexpr uint32_t kBaseBlock = 0u;
            constexpr uint32_t kWidth = 2u; // One 128x128 PSMT4 page.

            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 0u), 0u,
                     "PSMT4 origin should map to nibble offset 0");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 1u, 0u), 8u,
                     "PSMT4 x=1 should advance to the next packed nibble group");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 1u), 16u,
                     "PSMT4 second source row should follow the manual's row packing");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 2u), 65u,
                     "PSMT4 third source row should include the manual's odd-row permutation");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 3u), 81u,
                     "PSMT4 fourth source row should stay in the first block's manual column layout");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 31u, 15u), 511u,
                     "PSMT4 final texel in the first 32x16 block should land at the end of the block");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 32u, 0u), 1024u,
                     "PSMT4 x=32 should advance to the next swizzled block in the page");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 32u, 16u), 1536u,
                     "PSMT4 x=32,y=16 should follow the manual's second block-row permutation");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 64u, 0u), 4096u,
                     "PSMT4 x=64 should advance to the third swizzled block column in the page");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 96u, 112u), 15872u,
                     "PSMT4 bottom-right block origin should match the manual's page permutation");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 127u, 127u), 16383u,
                     "PSMT4 final texel in a 128x128 page should land at the end of the page");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 128u, 0u), 16384u,
                     "PSMT4 x=128 should advance to the next page of nibble addresses");
        });

        tc.Run("PSMT4 large atlases keep manual page layout across 512x512 textures", [](TestCase &t)
        {
            constexpr uint32_t kBaseBlock = 64u;
            constexpr uint32_t kWidth = 8u; // 512 pixel-wide T4 atlas, like Veronica font pages.
            constexpr uint32_t kCoords[][2] = {
                {0u, 0u},
                {31u, 15u},
                {32u, 0u},
                {95u, 31u},
                {127u, 127u},
                {128u, 0u},
                {255u, 127u},
                {256u, 0u},
                {383u, 127u},
                {384u, 128u},
                {511u, 511u},
            };

            for (const auto &coord : kCoords)
            {
                const uint32_t x = coord[0];
                const uint32_t y = coord[1];
                t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, x, y),
                         referenceAddrPSMT4(kBaseBlock, kWidth, x, y),
                         "PSMT4 512x512 atlas mapping should match the GS manual for every sampled page boundary");
            }
        });

        tc.Run("GS T4 triangle sampling reads manual-layout texels from a 512x512 atlas", [](TestCase &t)
        {
            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrame =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (4ull << 16) |
                (0ull << 32) |
                (4ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (8ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                (9ull << 26) |
                (9ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                (1ull << 4);
            constexpr uint64_t kRgbaq = 0x3F80000080808080ull;

            auto packFloat = [](float value) -> uint32_t
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };

            auto packSt = [&](float s, float tVal) -> uint64_t
            {
                return static_cast<uint64_t>(packFloat(s)) |
                       (static_cast<uint64_t>(packFloat(tVal)) << 32);
            };

            const struct SampleCase
            {
                uint32_t x;
                uint32_t y;
                uint8_t index;
                uint32_t color;
            } cases[] = {
                {5u, 5u, 1u, 0xFF0000FFu},
                {129u, 5u, 2u, 0xFF00FF00u},
                {257u, 5u, 3u, 0xFFFF0000u},
                {385u, 129u, 4u, 0xFFFFFFFFu},
            };

            for (const auto &sample : cases)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                writeReferencePSMT4Texel(vram, kTexTbp, 8u, sample.x, sample.y, sample.index);
                const uint32_t clutOff = referenceAddrPSMCT32(kClutCbp, 1u, sample.index, 0u);
                std::memcpy(vram.data() + clutOff, &sample.color, sizeof(sample.color));

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_ALPHA_1, 0ull);
                gs.writeRegister(GS_REG_TEX0_1, kTex0);
                gs.writeRegister(GS_REG_TEX1_1, 0ull);
                gs.writeRegister(GS_REG_PRIM, kPrim);
                gs.writeRegister(GS_REG_RGBAQ, kRgbaq);

                const float s = (static_cast<float>(sample.x) + 0.25f) / 512.0f;
                const float tVal = (static_cast<float>(sample.y) + 0.25f) / 512.0f;
                gs.writeRegister(GS_REG_ST, packSt(s, tVal));
                gs.writeRegister(GS_REG_XYZ2, 0ull);
                gs.writeRegister(GS_REG_ST, packSt(s, tVal));
                gs.writeRegister(GS_REG_XYZ2, (64ull << 0) | (0ull << 16));
                gs.writeRegister(GS_REG_ST, packSt(s, tVal));
                gs.writeRegister(GS_REG_XYZ2, (0ull << 0) | (64ull << 16));

                const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u);
                t.Equals(pixel, sample.color,
                         "T4 triangle sampling should fetch the manual-layout atlas texel from the correct 128x128 page");
            }
        });

        tc.Run("PSMT8 address mapping matches Veronica Conv8to32 layout", [](TestCase &t)
        {
            constexpr uint32_t kBaseBlock = 0u;
            constexpr uint32_t kWidth = 2u; // One 128x64 PSMT8 page.

            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 0u), 0u,
                     "PSMT8 origin should map to byte offset 0");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 1u, 0u), 4u,
                     "PSMT8 x=1 should follow Veronica's Conv8to32 byte interleave");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 1u), 8u,
                     "PSMT8 second source row should land on the next Conv8to32 row stride");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 2u), 33u,
                     "PSMT8 third source row should preserve Veronica's odd-row shuffle");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 3u), 41u,
                     "PSMT8 fourth source row should preserve Veronica's alternating block rows");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 15u, 15u), 255u,
                     "PSMT8 final texel in the first 16x16 block should end at byte 255");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 16u, 0u), 256u,
                     "PSMT8 x=16 should advance to the next 16x16 block");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 16u, 16u), 768u,
                     "PSMT8 x=16,y=16 should include both block-column and block-row offsets");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 32u, 0u), 1024u,
                     "PSMT8 x=32 should advance to the third block column in the page");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 64u, 0u), 4096u,
                     "PSMT8 x=64 should advance to the second page half");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 96u, 48u), 7680u,
                     "PSMT8 lower-right interior block should follow Veronica's page permutation");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 127u, 63u), 8191u,
                     "PSMT8 final texel in a 128x64 page should land at the final byte");
        });

        tc.Run("GIF REGLIST with odd register count consumes 128-bit padding before next tag", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_REGLIST, 1u, false));
            appendU64(packet, 0x0ull); // REGS[0] = PRIM
            appendU64(packet, 0x0000000000000006ull); // PRIM write
            appendU64(packet, 0xDEADBEEFCAFEBABEull); // required REGLIST pad qword

            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t payload[16] = {
                0x31u, 0x32u, 0x33u, 0x34u,
                0x35u, 0x36u, 0x37u, 0x38u,
                0x39u, 0x3Au, 0x3Bu, 0x3Cu,
                0x3Du, 0x3Eu, 0x3Fu, 0x40u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vram[off + c] != payload[x * 4u + c])
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "odd REGLIST payload should not corrupt alignment of the following IMAGE tag");
        });

        // MKSM: an upload of whole-byte texels is copied a run of a row at a time
        tc.Run("IMAGE upload of PSMT8 rows at an offset lands every texel", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kW = 5u, kH = 3u, kX = 3u, kY = 2u, kBw = 2u;
            const uint64_t bitblt = (static_cast<uint64_t>(kBw) << 48) | (static_cast<uint64_t>(GS_PSM_T8) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, (static_cast<uint64_t>(kX) << 32) | (static_cast<uint64_t>(kY) << 48));
            gs.writeRegister(GS_REG_TRXREG, static_cast<uint64_t>(kW) | (static_cast<uint64_t>(kH) << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            uint8_t payload[16];
            for (uint32_t i = 0; i < 16u; ++i)
                payload[i] = static_cast<uint8_t>(0x40u + i);
            packet.insert(packet.end(), payload, payload + sizeof(payload));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool ok = true;
            for (uint32_t y = 0; y < kH; ++y)
                for (uint32_t x = 0; x < kW; ++x)
                    ok = ok && vram[GSPSMT8::addrPSMT8(0u, kBw, kX + x, kY + y)] == payload[y * kW + x];
            t.IsTrue(ok, "each texel of a 5x3 PSMT8 upload at (3, 2) should be at its swizzled address");
            t.Equals(static_cast<uint32_t>(vram[GSPSMT8::addrPSMT8(0u, kBw, kX + kW, kY)]), 0u,
                     "the texel after a row's end should stay untouched");
        });

        // MKSM: the PSMT8 run writer of uploads matches the per-texel write across pages and blocks
        tc.Run("PSMT8 row run writes the same bytes as per-texel writes", [](TestCase &t)
        {
            GSMem::InitLookupTables();
            std::vector<uint8_t> a(PS2_GS_VRAM_SIZE, 0u), b(PS2_GS_VRAM_SIZE, 0u);
            std::vector<uint8_t> src(300);
            for (size_t i = 0; i < src.size(); ++i)
                src[i] = static_cast<uint8_t>(i * 7u + 1u);
            struct Case { uint32_t bp, bw, x, y, n; };
            const Case cases[] = {{0u, 2u, 0u, 0u, 128u}, {0u, 4u, 100u, 63u, 300u}, {37u, 6u, 5u, 70u, 251u}, {640u, 10u, 250u, 129u, 17u}};
            bool same = true;
            for (const Case &c : cases)
            {
                GSMem::WriteRunP8(a.data(), c.bp, c.bw, c.x, c.y, src.data(), c.n);
                for (uint32_t i = 0; i < c.n; ++i)
                    GSMem::WriteP8(b.data(), c.bp, c.bw, c.x + i, c.y, src[i]);
                same = same && a == b;
            }
            t.IsTrue(same, "WriteRunP8 should leave GS memory as WriteP8 texel by texel does");
        });

        tc.Run("GIF REGLIST NREG=0 is treated as sixteen descriptors", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_REGLIST, 0u, false)); // NREG=0 -> 16 regs
            appendU64(packet, 0ull); // 16x PRIM descriptors
            for (uint32_t i = 0; i < 16u; ++i)
            {
                appendU64(packet, static_cast<uint64_t>(i));
            }

            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t payload[16] = {
                0x51u, 0x52u, 0x53u, 0x54u,
                0x55u, 0x56u, 0x57u, 0x58u,
                0x59u, 0x5Au, 0x5Bu, 0x5Cu,
                0x5Du, 0x5Eu, 0x5Fu, 0x60u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vram[off + c] != payload[x * 4u + c])
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "NREG=0 REGLIST should consume 16 data words and keep following tag aligned");
        });

        tc.Run("GS SIGNAL and FINISH set CSR bits that clear by CSR write-one acknowledge", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());

            const uint64_t signalValue = (0xFFFFFFFFull << 32) | 0x11223344ull;
            gs.writeRegister(GS_REG_SIGNAL, signalValue);
            gs.writeRegister(GS_REG_FINISH, 0u);

            t.IsTrue((mem.gs().csr & 0x1ull) != 0ull, "SIGNAL should raise CSR.SIGNAL");
            t.IsTrue((mem.gs().csr & 0x2ull) != 0ull, "FINISH should raise CSR.FINISH");
            t.Equals(static_cast<uint32_t>(mem.gs().siglblid & 0xFFFFFFFFull), 0x11223344u, "SIGNAL should update SIGLBLID low dword");

            mem.write64(0x12001000u, 0x1ull);
            t.IsTrue((mem.gs().csr & 0x1ull) == 0ull, "writing CSR bit0 should acknowledge SIGNAL");
            t.IsTrue((mem.gs().csr & 0x2ull) != 0ull, "acknowledging SIGNAL should not clear FINISH");

            mem.write32(0x12001000u, 0x2u);
            t.IsTrue((mem.gs().csr & 0x2ull) == 0ull, "writing CSR bit1 should acknowledge FINISH");
        });

        tc.Run("GIF IMAGE packet writes host-to-local data into GS VRAM", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            // Setup for host->local transfer to DBP=0, DBW=1, PSMCT32, rect 2x2.
            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(0u) << 24) |     // SPSM
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(0u) << 56);      // DPSM (CT32)
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (2ull << 0) | (2ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);

            const uint8_t payload[16] = {
                0x10u, 0x11u, 0x12u, 0x13u,
                0x20u, 0x21u, 0x22u, 0x23u,
                0x30u, 0x31u, 0x32u, 0x33u,
                0x40u, 0x41u, 0x42u, 0x43u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool same = true;
            for (uint32_t y = 0; y < 2u && same; ++y)
            {
                for (uint32_t x = 0; x < 2u; ++x)
                {
                    const uint32_t pixelIndex = y * 2u + x;
                    const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, y);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (vram[off + c] != payload[pixelIndex * 4u + c])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (!same)
                        break;
                }
            }
            t.IsTrue(same, "GIF IMAGE transfer should write payload bytes into GS VRAM");
        });

        tc.Run("GIF FLG=3 (IMAGE2) packet writes host-to-local data like IMAGE", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            // Setup for host->local transfer to DBP=0, DBW=1, PSMCT32, rect 2x2.
            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(0u) << 24) |     // SPSM
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(0u) << 56);      // DPSM (CT32)
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (2ull << 0) | (2ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_DISABLED, 0u, true));
            appendU64(packet, 0ull);

            const uint8_t payload[16] = {
                0x10u, 0x11u, 0x12u, 0x13u,
                0x20u, 0x21u, 0x22u, 0x23u,
                0x30u, 0x31u, 0x32u, 0x33u,
                0x40u, 0x41u, 0x42u, 0x43u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool same = true;
            for (uint32_t y = 0; y < 2u && same; ++y)
            {
                for (uint32_t x = 0; x < 2u; ++x)
                {
                    const uint32_t pixelIndex = y * 2u + x;
                    const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, y);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (vram[off + c] != payload[pixelIndex * 4u + c])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (!same)
                        break;
                }
            }
            t.IsTrue(same, "GIF FLG=3 transfer should write payload bytes into GS VRAM like IMAGE");
        });

        tc.Run("GIF load-image packet uses native upload fast path", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            const uint64_t trxpos = 0ull;
            const uint64_t trxreg = (2ull << 0) | (2ull << 32);
            const uint64_t trxdir = 0ull;

            const uint8_t payload[16] = {
                0x10u, 0x11u, 0x12u, 0x13u,
                0x20u, 0x21u, 0x22u, 0x23u,
                0x30u, 0x31u, 0x32u, 0x33u,
                0x40u, 0x41u, 0x42u, 0x43u,
            };

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(4u, GIF_FMT_PACKED, 1u, false));
            appendU64(packet, 0x0Eull);
            appendGifAd(packet, bitblt, GS_REG_BITBLTBUF);
            appendGifAd(packet, trxpos, GS_REG_TRXPOS);
            appendGifAd(packet, trxreg, GS_REG_TRXREG);
            appendGifAd(packet, trxdir, GS_REG_TRXDIR);
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(gs.nativeImageUploadCount(), 1ull, "load-image packet should use the native image upload fast path");

            bool same = true;
            for (uint32_t y = 0; y < 2u && same; ++y)
            {
                for (uint32_t x = 0; x < 2u; ++x)
                {
                    const uint32_t pixelIndex = y * 2u + x;
                    const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, y);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (vram[off + c] != payload[pixelIndex * 4u + c])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (!same)
                        break;
                }
            }
            t.IsTrue(same, "native load-image upload should preserve pixel payload");
        });

        tc.Run("GS local-to-host transfer supports partial incremental reads", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            for (uint32_t x = 0; x < 4u; ++x)
            {
                const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    vram[off + c] = static_cast<uint8_t>(0xA0u + x * 4u + c);
                }
            }

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(0u) << 24) |     // SPSM (CT32)
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32)); // 4 pixels, 1 row -> 16 bytes
            gs.writeRegister(GS_REG_TRXDIR, 1ull);

            uint8_t bufA[8] = {};
            uint8_t bufB[16] = {};

            const uint32_t nA = gs.consumeLocalToHostBytes(bufA, 6u);
            const uint32_t nB = gs.consumeLocalToHostBytes(bufB, 16u);
            const uint32_t nC = gs.consumeLocalToHostBytes(bufB, 4u);

            t.Equals(nA, 6u, "first partial read should consume requested bytes");
            t.Equals(nB, 10u, "second read should consume the remaining bytes");
            t.Equals(nC, 0u, "buffer should be empty after all bytes are consumed");

            bool bytesOk = true;
            for (uint32_t i = 0; i < 6u; ++i)
            {
                if (bufA[i] != static_cast<uint8_t>(0xA0u + i))
                    bytesOk = false;
            }
            for (uint32_t i = 0; i < 10u; ++i)
            {
                if (bufB[i] != static_cast<uint8_t>(0xA6u + i))
                    bytesOk = false;
            }
            t.IsTrue(bytesOk, "partial reads should return local->host data in-order");
        });

        tc.Run("GS CT24 host-local-host transfer preserves 24-bit RGB payload", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(1u) << 24) |     // SPSM CT24
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(1u) << 56);      // DPSM CT24
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (2ull << 0) | (1ull << 32)); // 2 pixels
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t rgbData[16] = {
                0x11u, 0x22u, 0x33u,
                0x44u, 0x55u, 0x66u,
                0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
            };
            packet.insert(packet.end(), rgbData, rgbData + sizeof(rgbData));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            // Read back from local to host in CT24.
            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[16] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));

            t.Equals(outBytes, 6u, "CT24 local->host read should output 3 bytes per pixel");
            t.Equals(out[0], static_cast<uint8_t>(0x11u), "pixel0 R should roundtrip");
            t.Equals(out[1], static_cast<uint8_t>(0x22u), "pixel0 G should roundtrip");
            t.Equals(out[2], static_cast<uint8_t>(0x33u), "pixel0 B should roundtrip");
            t.Equals(out[3], static_cast<uint8_t>(0x44u), "pixel1 R should roundtrip");
            t.Equals(out[4], static_cast<uint8_t>(0x55u), "pixel1 G should roundtrip");
            t.Equals(out[5], static_cast<uint8_t>(0x66u), "pixel1 B should roundtrip");
        });

        tc.Run("GS PSMT4 host-local-host keeps nibble packing stable", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(20u) << 24) |    // SPSM PSMT4
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(20u) << 56);     // DPSM PSMT4
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32)); // 4 texels => 2 bytes
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t nibbleData[16] = {0x21u, 0x43u};
            packet.insert(packet.end(), nibbleData, nibbleData + sizeof(nibbleData));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[8] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));

            t.Equals(outBytes, 2u, "PSMT4 local->host should return packed nibble bytes");
            t.Equals(out[0], static_cast<uint8_t>(0x21u), "packed nibble byte 0 should roundtrip");
            t.Equals(out[1], static_cast<uint8_t>(0x43u), "packed nibble byte 1 should roundtrip");
        });

        tc.Run("GS PSMT4 host-local upload keeps position across split IMAGE packets", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (8ull << 0) | (8ull << 32)); // 64 texels => 32 bytes
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            uint8_t packedSource[32] = {};
            for (uint32_t i = 0; i < 32u; ++i)
            {
                packedSource[i] = static_cast<uint8_t>(0x10u + i);
            }

            std::vector<uint8_t> packetA;
            appendU64(packetA, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packetA, 0ull);
            packetA.insert(packetA.end(), packedSource, packedSource + 16u);

            std::vector<uint8_t> packetB;
            appendU64(packetB, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packetB, 0ull);
            packetB.insert(packetB.end(), packedSource + 16u, packedSource + 32u);

            gs.processGIFPacket(packetA.data(), static_cast<uint32_t>(packetA.size()));
            gs.processGIFPacket(packetB.data(), static_cast<uint32_t>(packetB.size()));

            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[32] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));

            t.Equals(outBytes, 32u, "split T4 IMAGE upload should fill the full packed byte range");
            for (uint32_t i = 0; i < 32u; ++i)
            {
                t.Equals(out[i], packedSource[i], "split T4 IMAGE upload should preserve packed nibble order");
            }
        });

        tc.Run("GS CT32 upload aliases cleanly into later PSMT8 sampling", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexWidth = 128u;
            constexpr uint32_t kTexHeight = 64u;
            constexpr uint32_t kUploadWidth = 64u;
            constexpr uint32_t kUploadHeight = 32u;
            constexpr uint32_t kTexTbp = 0u;
            constexpr uint32_t kTexTbw = 2u;

            std::vector<uint8_t> source(kTexWidth * kTexHeight, 0u);
            for (uint32_t i = 0; i < source.size(); ++i)
            {
                source[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
            }

            std::vector<uint16_t> rawToUpload(8192u, 0xFFFFu);
            for (uint32_t y = 0; y < kUploadHeight; ++y)
            {
                for (uint32_t x = 0; x < kUploadWidth; ++x)
                {
                    const uint32_t rawBase = referenceAddrPSMCT32(kTexTbp, 1u, x, y);
                    const uint32_t uploadBase = ((y * kUploadWidth) + x) * 4u;
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        rawToUpload[rawBase + c] = static_cast<uint16_t>(uploadBase + c);
                    }
                }
            }

            bool inverseComplete = true;
            for (uint16_t byteOff : rawToUpload)
            {
                if (byteOff == 0xFFFFu)
                {
                    inverseComplete = false;
                    break;
                }
            }
            t.IsTrue(inverseComplete,
                     "reference CT32 raw-to-upload map should cover every byte in a 64x32 CT32 page");

            std::vector<uint8_t> upload(kUploadWidth * kUploadHeight * 4u, 0u);
            for (uint32_t y = 0; y < kTexHeight; ++y)
            {
                for (uint32_t x = 0; x < kTexWidth; ++x)
                {
                    const uint32_t texelIndex = y * kTexWidth + x;
                    const uint32_t rawOff = referenceAddrPSMT8(kTexTbp, kTexTbw, x, y);
                    const uint32_t uploadOff = rawToUpload[rawOff];
                    upload[uploadOff] = source[texelIndex];
                }
            }

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24) |
                (static_cast<uint64_t>(kTexTbp) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (static_cast<uint64_t>(kUploadWidth) << 0) |
                                            (static_cast<uint64_t>(kUploadHeight) << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(static_cast<uint16_t>(upload.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            packet.insert(packet.end(), upload.begin(), upload.end());
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool aliasOk = true;
            uint32_t badX = 0u;
            uint32_t badY = 0u;
            uint32_t got = 0u;
            uint32_t expected = 0u;
            for (uint32_t y = 0; y < kTexHeight && aliasOk; ++y)
            {
                for (uint32_t x = 0; x < kTexWidth; ++x)
                {
                    const uint32_t texelOff = GSPSMT8::addrPSMT8(kTexTbp, kTexTbw, x, y);
                    got = vram[texelOff];
                    expected = source[y * kTexWidth + x];
                    if (got != expected)
                    {
                        aliasOk = false;
                        badX = x;
                        badY = y;
                        break;
                    }
                }
            }

            if (!aliasOk)
            {
                t.Fail("CT32 image upload should preserve Veronica's later PSMT8 sampling layout "
                       "(first mismatch at x=" + std::to_string(badX) +
                       ", y=" + std::to_string(badY) +
                       ", got " + std::to_string(got) +
                       ", expected " + std::to_string(expected) + ")");
            }
        });

        tc.Run("GS PSMT4 local-local copy respects swizzled page layout", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kSrcBp = 64u;
            constexpr uint32_t kDstBp = 96u;
            constexpr uint64_t kUploadBitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(2u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(kSrcBp) << 32) |
                (static_cast<uint64_t>(2u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            constexpr uint64_t kCopyBitblt =
                (static_cast<uint64_t>(kSrcBp) << 0) |
                (static_cast<uint64_t>(2u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(kDstBp) << 32) |
                (static_cast<uint64_t>(2u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            constexpr uint64_t kCopyPos =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(0u) << 16) |
                (static_cast<uint64_t>(32u) << 32) |
                (static_cast<uint64_t>(16u) << 48);
            constexpr uint64_t kReadBitblt =
                (static_cast<uint64_t>(kDstBp) << 0) |
                (static_cast<uint64_t>(2u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(2u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            constexpr uint64_t kReadPos =
                (static_cast<uint64_t>(32u) << 0) |
                (static_cast<uint64_t>(16u) << 16);
            constexpr uint64_t kRect = (8ull << 0) | (4ull << 32);
            const uint8_t packedSource[16] = {
                0x10u, 0x32u, 0x54u, 0x76u,
                0x98u, 0xBAu, 0xDCu, 0xFEu,
                0x01u, 0x23u, 0x45u, 0x67u,
                0x89u, 0xABu, 0xCDu, 0xEFu
            };

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            packet.insert(packet.end(), packedSource, packedSource + sizeof(packedSource));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            gs.writeRegister(GS_REG_BITBLTBUF, kCopyBitblt);
            gs.writeRegister(GS_REG_TRXPOS, kCopyPos);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 2ull);

            gs.writeRegister(GS_REG_BITBLTBUF, kReadBitblt);
            gs.writeRegister(GS_REG_TRXPOS, kReadPos);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 1ull);

            uint8_t out[16] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));
            t.Equals(outBytes, 16u, "PSMT4 local-local copy should preserve the full packed byte count");
            for (size_t i = 0; i < sizeof(packedSource); ++i)
            {
                t.Equals(out[i], packedSource[i], "PSMT4 local-local copy should preserve packed nibble order");
            }
        });

        tc.Run("GS T4 CSM1 CLUT cache survives source VRAM reuse", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint32_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (2ull << 61); // CLD=2: load and remember CBP0
            constexpr uint64_t kTex0LoadIfCbp0Changed =
                (kTex0 & ~(7ull << 61)) | (4ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |  // TME
                (1ull << 8);   // FST
            constexpr uint32_t kExpectedColor = 0x800000FFu; // RGBA = (255,0,0,128)
            constexpr uint32_t kWrongColor = 0x8000FF00u;    // RGBA = (0,255,0,128)

            const uint32_t texNibbleAddr = GSPSMT4::addrPSMT4(kTexTbp, 1u, 0u, 0u);
            const uint32_t texByteOff = texNibbleAddr >> 1;
            vram[texByteOff] = static_cast<uint8_t>((vram[texByteOff] & 0xF0u) | 0x08u);

            // CSM1 stores logical entry 8 at row 1, column 0 after the CLUT swizzle.
            const uint32_t wrongClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 8u, 0u);
            const uint32_t expectedClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 0u, 1u);
            std::memcpy(vram.data() + wrongClutOff, &kWrongColor, sizeof(kWrongColor));
            std::memcpy(vram.data() + expectedClutOff, &kExpectedColor, sizeof(kExpectedColor));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);

            // TEX0 loads the palette into the GS CLUT temporary buffer. The
            // source VRAM can subsequently be reused without changing the
            // palette seen by this draw.
            std::memcpy(vram.data() + expectedClutOff, &kWrongColor, sizeof(kWrongColor));
            gs.writeRegister(GS_REG_TEX0_1, kTex0LoadIfCbp0Changed);

            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "T4 CSM1 lookup should keep the cached palette after its source VRAM is reused");
        });

        tc.Run("GS texture page buffer hides local-memory writes until TEXFLUSH", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTextureTbp = 32u; // Physical GS page 1.
            constexpr uint64_t kFrame =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor = 2ull << 16;
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTextureTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) | // TME
                (1ull << 8);  // FST
            constexpr uint32_t kInitialColor = 0x80112233u;
            constexpr uint32_t kUpdatedColor = 0x80445566u;

            gs.WriteVram(GS_PSM_CT32, kTextureTbp, 1u, 0u, 0u, kInitialColor);
            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);

            const auto drawPixel = [&gs](uint32_t x)
            {
                const uint64_t xy0 = static_cast<uint64_t>(x * 16u);
                const uint64_t xy1 = static_cast<uint64_t>((x + 1u) * 16u) |
                                     (static_cast<uint64_t>(16u) << 16u);
                gs.writeRegister(GS_REG_UV, 0ull);
                gs.writeRegister(GS_REG_XYZ2, xy0);
                gs.writeRegister(GS_REG_UV, 0ull);
                gs.writeRegister(GS_REG_XYZ2, xy1);
            };

            drawPixel(0u); // Fills the hardware texture page buffer.
            gs.WriteVram(GS_PSM_CT32, kTextureTbp, 1u, 0u, 0u, kUpdatedColor);
            drawPixel(1u);
            gs.writeRegister(GS_REG_TEXFLUSH, 0ull);
            drawPixel(2u);

            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 0u, 0u), kInitialColor,
                     "the first sample should read the original texture page");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 1u, 0u), kInitialColor,
                     "writes to local memory must remain hidden by the cached texture page");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 2u, 0u), kUpdatedColor,
                     "TEXFLUSH must make the updated local-memory page visible to texture reads");
        });

        tc.Run("GS T8 CT32-uploaded CSM1 CLUT follows swizzled palette layout", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |  // TME
                (1ull << 8);   // FST
            constexpr uint64_t kClutBitblt =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24) |
                (static_cast<uint64_t>(kClutCbp) << 32) |
                (1ull << 48) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 56);
            constexpr uint64_t kClutRect =
                (16ull << 0) |
                (2ull << 32);
            constexpr uint32_t kExpectedColor = 0x80FFFFFFu;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 8u;

            std::vector<uint32_t> clut(32u, 0u);
            clut[16] = kExpectedColor;

            gs.writeRegister(GS_REG_BITBLTBUF, kClutBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kClutRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet,
                      makeGifTag(static_cast<uint16_t>((clut.size() * sizeof(uint32_t)) / 16u),
                                 GIF_FMT_IMAGE,
                                 0u,
                                 true));
            appendU64(packet, 0ull);
            const size_t payloadOffset = packet.size();
            packet.resize(payloadOffset + clut.size() * sizeof(uint32_t));
            std::memcpy(packet.data() + payloadOffset, clut.data(), clut.size() * sizeof(uint32_t));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "T8 CSM1 CLUT sampling should read CT32-uploaded palette entries through GS swizzled addressing");
        });

        tc.Run("GS T8 CSM1 applies CSA and masks CSA bit 4 for CT32 CLUTs", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (17ull << 56) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kExpectedColor = 0xFF204080u;
            constexpr uint32_t kWrongNoCsaColor = 0xFF00FF00u;
            constexpr uint32_t kWrongBit4Color = 0xFFFF0000u;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 0u;

            // CSA=17 is CSA=1 for a CT32 CLUT. Logical entry 16 is at
            // physical CSM1 entry 8 after address bits 3 and 4 are swapped.
            gs.WriteVram(GS_PSM_CT32, kClutCbp, 1u, 0u, 0u, kWrongNoCsaColor);
            gs.WriteVram(GS_PSM_CT32, kClutCbp, 1u, 8u, 0u, kExpectedColor);
            gs.WriteVram(GS_PSM_CT32, kClutCbp, 1u, 8u, 16u, kWrongBit4Color);

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "T8 CSM1 should offset by CSA while CT32 ignores the fifth CSA bit");
        });

        tc.Run("GS T4 CSM1 preserves CSA bit 4 for CT16 CLUTs", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT16) << 51) |
                (16ull << 56) |
                (1ull << 61);
            constexpr uint64_t kTexa = (0x80ull << 32);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint16_t kExpectedRed = 0x801Fu;
            constexpr uint16_t kWrongGreen = 0x83E0u;
            constexpr uint32_t kExpectedColor = 0x800000F8u;

            writePSMT4Texel(vram, kTexTbp, 1u, 0u, 0u, 1u);

            // CSA selects the destination in the temporary buffer, not a
            // different source coordinate. Seed the lower half first, then
            // replace the same source palette before loading CSA=16.
            gs.WriteVram(GS_PSM_CT16, kClutCbp, 1u, 1u, 0u, kWrongGreen);
            const uint64_t kTex0Lower = kTex0 & ~(0x1Full << 56);
            gs.writeRegister(GS_REG_TEX0_1, kTex0Lower);
            gs.WriteVram(GS_PSM_CT16, kClutCbp, 1u, 1u, 0u, kExpectedRed);
            gs.writeRegister(GS_REG_TEXFLUSH, 0ull);

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEXA, kTexa);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "CT16 CSM1 should retain CSA[4] instead of aliasing the upper palette onto the lower one");
        });

        tc.Run("GS TEX0 dimensions saturate at 1024 pixels", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (16ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (15ull << 26) |
                (15ull << 30) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4);
            constexpr uint32_t kExpectedColor = 0xFF3366CCu;
            constexpr uint32_t kUnsaturatedColor = 0xFF00FF00u;

            auto packFloat = [](float value) -> uint32_t
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };
            auto packSt = [&](float s, float tValue) -> uint64_t
            {
                return static_cast<uint64_t>(packFloat(s)) |
                       (static_cast<uint64_t>(packFloat(tValue)) << 32u);
            };

            gs.WriteVram(GS_PSM_CT32, kTexTbp, 16u, 1u, 0u, kExpectedColor);
            gs.WriteVram(GS_PSM_CT32, kTexTbp, 16u, 32u, 0u, kUnsaturatedColor);
            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x3F80000080808080ull);
            gs.writeRegister(GS_REG_ST, packSt(1.0f / 1024.0f, 0.0f));
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_ST, packSt(1.0f / 1024.0f, 0.0f));
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            const uint32_t sampled = gs.ReadVram(GS_PSM_CT32, 0u, 1u, 0u, 0u);
            t.Equals(sampled, kExpectedColor,
                     "TW/TH values above 10 should address a 1024-pixel texture instead of growing beyond GS limits");
        });

        tc.Run("GS backend replacement preserves canonical local memory", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kColor = 0xA55A33CCu;
            gs.WriteVram(GS_PSM_CT32, 64u, 1u, 3u, 2u, kColor);
            gs.setRasterBackend(nullptr);

            t.Equals(gs.ReadVram(GS_PSM_CT32, 64u, 1u, 3u, 2u), kColor,
                     "switching raster backends must retain the logical 4 MiB GS local memory");
        });

        tc.Run("GS TEX2 updates CLUT state independently from TEX0", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kWrongClutCbp = 128u;
            constexpr uint32_t kExpectedClutCbp = 192u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kWrongClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kTex2 =
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (static_cast<uint64_t>(kExpectedClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kWrongColor = 0xFF00FF00u;
            constexpr uint32_t kExpectedColor = 0xFF0000FFu;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 8u;

            const uint32_t wrongClutOff = GSPSMCT32::addrPSMCT32(kWrongClutCbp, 1u, 8u, 0u);
            const uint32_t expectedClutOff = GSPSMCT32::addrPSMCT32(kExpectedClutCbp, 1u, 8u, 0u);
            std::memcpy(vram.data() + wrongClutOff, &kWrongColor, sizeof(kWrongColor));
            std::memcpy(vram.data() + expectedClutOff, &kExpectedColor, sizeof(kExpectedColor));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEX2_1, kTex2);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "TEX2 should override the active CLUT base and format state without requiring a new TEX0 write");
        });

        tc.Run("GS TEXCLUT offsets T8 CLUT fetch coordinates", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kTexClut =
                (1ull << 0) |
                (3ull << 6) |
                (2ull << 12);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kWrongColor = 0xFF00FF00u;
            constexpr uint32_t kExpectedColor = 0xFF3366CCu;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 0u;

            const uint32_t wrongClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 0u, 0u);
            const uint32_t expectedClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 48u, 2u);
            std::memcpy(vram.data() + wrongClutOff, &kWrongColor, sizeof(kWrongColor));
            std::memcpy(vram.data() + expectedClutOff, &kExpectedColor, sizeof(kExpectedColor));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEXCLUT, kTexClut);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "TEXCLUT should offset the CLUT lookup coordinates instead of always starting from the CLUT base");
        });

        tc.Run("GS TEXA expands CT24 alpha and honors AEM for black texels", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (1ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT24) << 20) |
                (1ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kTexa =
                (0x55ull << 0) |
                (1ull << 15) |
                (0xAAull << 32);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kExpectedRed = 0x550000FFu;
            constexpr uint32_t kExpectedBlack = 0x00000000u;

            const uint32_t redOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            vram[redOff + 0u] = 0xFFu;
            vram[redOff + 1u] = 0x00u;
            vram[redOff + 2u] = 0x00u;
            vram[redOff + 3u] = 0x00u;

            const uint32_t blackOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 1u, 0u);
            vram[blackOff + 0u] = 0x00u;
            vram[blackOff + 1u] = 0x00u;
            vram[blackOff + 2u] = 0x00u;
            vram[blackOff + 3u] = 0x00u;

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEXA, kTexa);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);

            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            gs.writeRegister(GS_REG_UV, (16ull << 0));
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0));
            gs.writeRegister(GS_REG_UV, (16ull << 0));
            gs.writeRegister(GS_REG_XYZ2, (32ull << 0) | (16ull << 16));

            const uint32_t redPixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            const uint32_t blackPixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 0u);
            t.Equals(redPixel, kExpectedRed,
                     "TEXA should supply TA0 as the alpha for non-alpha CT24 texels");
            t.Equals(blackPixel, kExpectedBlack,
                     "TEXA AEM should force zero alpha when a CT24 texel is RGB=0");
        });

        tc.Run("GS TCC=0 MODULATE uses texture RGB and keeps vertex alpha", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (0ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (0ull << 34) |
                (0ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kTexturePixel =
                0x12u |
                (0x34u << 8) |
                (0x56u << 16) |
                (0x78u << 24);
            constexpr uint32_t kExpectedPixel =
                0x12u |
                (0x34u << 8) |
                (0x56u << 16) |
                (0x44u << 24);

            const uint32_t texOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            std::memcpy(vram.data() + texOff, &kTexturePixel, sizeof(kTexturePixel));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x44808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            t.Equals(pixel, kExpectedPixel,
                     "TCC=0 MODULATE should still use texture RGB while sourcing alpha from the shaded vertex");
        });

        tc.Run("GS HIGHLIGHT adds vertex alpha into RGB and texture alpha into A", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (0ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (2ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kTexturePixel =
                0x20u |
                (0x40u << 8) |
                (0x60u << 16) |
                (0x10u << 24);
            constexpr uint32_t kExpectedPixel =
                0x40u |
                (0x60u << 8) |
                (0x80u << 16) |
                (0x30u << 24);

            const uint32_t texOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            std::memcpy(vram.data() + texOff, &kTexturePixel, sizeof(kTexturePixel));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x20808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            t.Equals(pixel, kExpectedPixel,
                     "HIGHLIGHT should add the shaded vertex alpha into RGB and accumulate texture plus vertex alpha");
        });

        tc.Run("GS HIGHLIGHT2 keeps texture alpha while adding vertex alpha into RGB", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (0ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (3ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kTexturePixel =
                0x20u |
                (0x40u << 8) |
                (0x60u << 16) |
                (0x10u << 24);
            constexpr uint32_t kExpectedPixel =
                0x40u |
                (0x60u << 8) |
                (0x80u << 16) |
                (0x10u << 24);

            const uint32_t texOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            std::memcpy(vram.data() + texOff, &kTexturePixel, sizeof(kTexturePixel));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x20808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            t.Equals(pixel, kExpectedPixel,
                     "HIGHLIGHT2 should add the shaded vertex alpha into RGB while preserving the texture alpha");
        });

        tc.Run("GS TEX1 linear filter blends T4 STQ triangle samples", [](TestCase &t)
        {
            auto renderSamplePixel = [](uint64_t tex1Reg) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint32_t kTexTbp = 64u;
                constexpr uint32_t kClutCbp = 128u;
                constexpr uint64_t kFrame =
                    (0ull << 0) |
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);
                constexpr uint64_t kScissor =
                    (0ull << 0) |
                    (4ull << 16) |
                    (0ull << 32) |
                    (4ull << 48);
                constexpr uint64_t kTex0 =
                    (static_cast<uint64_t>(kTexTbp) << 0) |
                    (1ull << 14) |
                    (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                    (1ull << 26) |
                    (0ull << 30) |
                    (1ull << 34) |
                    (1ull << 35) |
                    (static_cast<uint64_t>(kClutCbp) << 37) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                    (1ull << 61);
                constexpr uint64_t kPrim =
                    static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                    (1ull << 4) |
                    (0ull << 8);
                constexpr uint64_t kRgbaq = 0x3F80000080808080ull;
                constexpr uint32_t kBlack = 0x80000000u;
                constexpr uint32_t kWhite = 0x80FFFFFFu;

                writePSMT4Texel(vram, kTexTbp, 1u, 0u, 0u, 0u);
                writePSMT4Texel(vram, kTexTbp, 1u, 1u, 0u, 1u);
                std::memcpy(vram.data() + kClutCbp * 256u + 0u * 4u, &kBlack, sizeof(kBlack));
                std::memcpy(vram.data() + kClutCbp * 256u + 1u * 4u, &kWhite, sizeof(kWhite));

                auto packFloat = [](float value) -> uint32_t
                {
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &value, sizeof(bits));
                    return bits;
                };

                auto packSt = [&](float s, float tVal) -> uint64_t
                {
                    return static_cast<uint64_t>(packFloat(s)) |
                           (static_cast<uint64_t>(packFloat(tVal)) << 32);
                };

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_ALPHA_1, 0ull);
                gs.writeRegister(GS_REG_TEX0_1, kTex0);
                gs.writeRegister(GS_REG_TEX1_1, tex1Reg);
                gs.writeRegister(GS_REG_PRIM, kPrim);
                gs.writeRegister(GS_REG_RGBAQ, kRgbaq);
                gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
                gs.writeRegister(GS_REG_XYZ2, 0ull);
                gs.writeRegister(GS_REG_ST, packSt(1.0f, 0.0f));
                gs.writeRegister(GS_REG_XYZ2, (64ull << 0) | (0ull << 16));
                gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
                gs.writeRegister(GS_REG_XYZ2, (0ull << 0) | (64ull << 16));

                return readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u);
            };

            constexpr uint64_t kTex1Linear =
                (1ull << 5) |
                (1ull << 6);

            const uint32_t nearestPixel = renderSamplePixel(0ull);
            const uint32_t linearPixel = renderSamplePixel(kTex1Linear);

            t.Equals(nearestPixel, 0x80000000u,
                     "point sampling should keep the sampled STQ triangle pixel on texel 0");

            const uint8_t linearR = static_cast<uint8_t>(linearPixel & 0xFFu);
            const uint8_t linearA = static_cast<uint8_t>((linearPixel >> 24) & 0xFFu);
            t.IsTrue(linearR > 0x10u && linearR < 0x70u,
                     "linear filtering should blend the STQ triangle sample between black and white T4 texels");
            t.Equals(linearA, static_cast<uint8_t>(0x80u),
                     "linear filtering should preserve the shared opaque alpha from the CLUT entries");
        });

        tc.Run("GS CLAMP modes transform texture coordinates before sampling", [](TestCase &t)
        {
            auto renderConstantUv = [](uint64_t clampReg,
                                       uint16_t fixedU,
                                       uint16_t fixedV) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint32_t kTexTbp = 64u;
                constexpr uint32_t kTexel0 = 0x800000FFu;
                constexpr uint32_t kTexel1 = 0x8000FF00u;
                constexpr uint32_t kTexel2 = 0x80FF0000u;
                constexpr uint32_t kTexel3 = 0x80FFFFFFu;
                constexpr uint32_t kTexelV3 = 0x80FFFF00u;
                constexpr uint64_t kFrame =
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);
                constexpr uint64_t kTex0 =
                    (static_cast<uint64_t>(kTexTbp) << 0) |
                    (1ull << 14) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                    (2ull << 26) |
                    (2ull << 30) |
                    (1ull << 34) |
                    (1ull << 35);
                constexpr uint64_t kPrim =
                    static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                    (1ull << 4) |
                    (1ull << 8);
                constexpr uint64_t kRgbaq = 0x3F80000080808080ull;

                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 0u, 0u, kTexel0);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 1u, 0u, kTexel1);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 2u, 0u, kTexel2);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 3u, 0u, kTexel3);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 0u, 3u, kTexelV3);

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, (3ull << 16) | (3ull << 48));
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_TEX0_1, kTex0);
                gs.writeRegister(GS_REG_CLAMP_1, clampReg);
                gs.writeRegister(GS_REG_PRIM, kPrim);
                gs.writeRegister(GS_REG_RGBAQ, kRgbaq);

                const uint64_t uv =
                    static_cast<uint64_t>(fixedU) |
                    (static_cast<uint64_t>(fixedV) << 16);
                gs.writeRegister(GS_REG_UV, uv);
                gs.writeRegister(GS_REG_XYZ2, 0ull);
                gs.writeRegister(GS_REG_UV, uv);
                gs.writeRegister(GS_REG_XYZ2, 32ull);
                gs.writeRegister(GS_REG_UV, uv);
                gs.writeRegister(GS_REG_XYZ2, (32ull << 16));

                return readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            };

            constexpr uint64_t kClamp = 1ull;
            constexpr uint64_t kRegionClamp =
                2ull |
                (1ull << 4) |
                (2ull << 14);
            constexpr uint64_t kRegionRepeat =
                3ull |
                (1ull << 4) |
                (2ull << 14);

            t.Equals(renderConstantUv(0ull, 4u * 16u, 0u), 0x800000FFu,
                     "REPEAT should wrap texel 4 to texel 0 for a four-wide texture");
            t.Equals(renderConstantUv(0ull, 0u, 4u * 16u), 0x800000FFu,
                     "REPEAT should wrap texel row 4 to row 0 for a four-high texture");
            t.Equals(renderConstantUv(kClamp, 4u * 16u, 0u), 0x80FFFFFFu,
                     "CLAMP should hold texel 4 at the last texel");
            t.Equals(renderConstantUv(kRegionClamp, 3u * 16u, 0u), 0x80FF0000u,
                     "REGION_CLAMP should hold texel 3 at MAXU=2");
            t.Equals(renderConstantUv(kRegionRepeat, 4u * 16u, 0u), 0x80FF0000u,
                     "REGION_REPEAT should calculate (U & UMSK) | UFIX");
        });

        tc.Run("GS STQ triangle interpolation divides homogeneous coordinates after DDA", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrame =
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (2ull << 26) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                (1ull << 4);
            constexpr uint32_t kAffineTexel = 0x800000FFu;
            constexpr uint32_t kHomogeneousTexel = 0x8000FF00u;

            auto packFloat = [](float value) -> uint32_t
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };
            auto packSt = [&](float s, float tVal) -> uint64_t
            {
                return static_cast<uint64_t>(packFloat(s)) |
                       (static_cast<uint64_t>(packFloat(tVal)) << 32);
            };
            auto packRgbaq = [&](float q) -> uint64_t
            {
                return 0x80808080ull |
                       (static_cast<uint64_t>(packFloat(q)) << 32);
            };

            writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 1u, 0u, kAffineTexel);
            writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 2u, 0u, kHomogeneousTexel);

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, (4ull << 16) | (4ull << 48));
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_CLAMP_1, 1ull);
            gs.writeRegister(GS_REG_PRIM, kPrim);

            gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
            gs.writeRegister(GS_REG_RGBAQ, packRgbaq(1.0f));
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_ST, packSt(2.0f, 0.0f));
            gs.writeRegister(GS_REG_RGBAQ, packRgbaq(2.0f));
            gs.writeRegister(GS_REG_XYZ2, 64ull);
            gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
            gs.writeRegister(GS_REG_RGBAQ, packRgbaq(1.0f));
            gs.writeRegister(GS_REG_XYZ2, (64ull << 16));

            const uint32_t pixel =
                readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u);
            t.Equals(pixel, kHomogeneousTexel,
                     "the DDA should interpolate S=0.75 and Q=1.375, selecting texel 2 after S/Q");
        });

        tc.Run("GS alpha-test AFAIL independently masks framebuffer and depth", [](TestCase &t)
        {
            constexpr uint32_t kInitialFramebuffer = 0xAB030201u;
            constexpr uint32_t kInitialDepth = 0x11111111u;
            constexpr uint64_t kTestBase =
                1ull |                  // ATE
                (5ull << 1) |           // ATST = GEQUAL
                (0x80ull << 4) |       // AREF
                (1ull << 16) |         // ZTE
                (1ull << 17);          // ZTST = ALWAYS

            const GsPixelTestResult keep =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (0ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(keep.framebuffer, kInitialFramebuffer,
                     "AFAIL=KEEP should preserve the framebuffer");
            t.Equals(keep.depth, kInitialDepth,
                     "AFAIL=KEEP should preserve depth");

            const GsPixelTestResult framebufferOnly =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (1ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(framebufferOnly.framebuffer, 0x00563412u,
                     "AFAIL=FB_ONLY should update RGBA");
            t.Equals(framebufferOnly.depth, kInitialDepth,
                     "AFAIL=FB_ONLY should preserve depth");

            const GsPixelTestResult depthOnly =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (2ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(depthOnly.framebuffer, kInitialFramebuffer,
                     "AFAIL=ZB_ONLY should preserve the framebuffer");
            t.Equals(depthOnly.depth, 0x22222222u,
                     "AFAIL=ZB_ONLY should update depth");

            const GsPixelTestResult rgbOnly =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (3ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(rgbOnly.framebuffer, 0xAB563412u,
                     "AFAIL=RGB_ONLY should preserve destination alpha on CT32");
            t.Equals(rgbOnly.depth, kInitialDepth,
                     "AFAIL=RGB_ONLY should preserve depth");
        });

        tc.Run("GS RGB_ONLY falls back to FB_ONLY outside CT32", [](TestCase &t)
        {
            constexpr uint32_t kInitialDepth = 0x11111111u;
            constexpr uint64_t kTest =
                1ull |
                (5ull << 1) |
                (0x80ull << 4) |
                (3ull << 12) |
                (1ull << 16) |
                (1ull << 17);

            const GsPixelTestResult ct24 =
                drawGsPixelForTests(GS_PSM_CT24, kTest, false,
                                    0x00030201u, kInitialDepth, 0x00u);
            t.Equals(ct24.framebuffer, 0x00563412u,
                     "RGB_ONLY should write the full CT24 framebuffer pixel");
            t.Equals(ct24.depth, kInitialDepth,
                     "RGB_ONLY-as-FB_ONLY should preserve CT24 depth");

            const GsPixelTestResult ct16 =
                drawGsPixelForTests(GS_PSM_CT16, kTest, false,
                                    0x8001u, kInitialDepth, 0x00u);
            t.Equals(ct16.framebuffer, 0x28C2u,
                     "RGB_ONLY should write RGB and alpha for CT16");
            t.Equals(ct16.depth, kInitialDepth,
                     "RGB_ONLY-as-FB_ONLY should preserve CT16 depth");
        });

        tc.Run("GS ZMSK suppresses depth without suppressing framebuffer writes", [](TestCase &t)
        {
            constexpr uint64_t kTest =
                1ull |
                (5ull << 1) |
                (0x80ull << 4) |
                (1ull << 16) |
                (1ull << 17);
            const GsPixelTestResult result =
                drawGsPixelForTests(GS_PSM_CT32, kTest, true,
                                    0xAB030201u, 0x11111111u, 0x80u);

            t.Equals(result.framebuffer, 0x80563412u,
                     "a passing alpha test should write the framebuffer");
            t.Equals(result.depth, 0x11111111u,
                     "ZMSK should preserve depth");
        });

        tc.Run("GS DATE and DATM inspect the framebuffer-format alpha bit", [](TestCase &t)
        {
            constexpr uint32_t kInitialDepth = 0x11111111u;
            constexpr uint64_t kTestBase =
                (1ull << 14) |          // DATE
                (1ull << 16) |          // ZTE
                (1ull << 17);           // ZTST = ALWAYS

            const GsPixelTestResult ct32ZeroPass =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase, false,
                                    0x00030201u, kInitialDepth, 0x80u);
            t.Equals(ct32ZeroPass.framebuffer, 0x80563412u,
                     "DATM=0 should accept a clear CT32 alpha bit");
            t.Equals(ct32ZeroPass.depth, 0x22222222u,
                     "a passing CT32 DATE should allow depth");

            const GsPixelTestResult ct32OneFail =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase, false,
                                    0x80030201u, kInitialDepth, 0x80u);
            t.Equals(ct32OneFail.framebuffer, 0x80030201u,
                     "DATM=0 should reject a set CT32 alpha bit");
            t.Equals(ct32OneFail.depth, kInitialDepth,
                     "a failing CT32 DATE should reject depth");

            const GsPixelTestResult ct32OnePass =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (1ull << 15), false,
                                    0x80030201u, kInitialDepth, 0x80u);
            t.Equals(ct32OnePass.framebuffer, 0x80563412u,
                     "DATM=1 should accept a set CT32 alpha bit");

            const GsPixelTestResult ct16ZeroPass =
                drawGsPixelForTests(GS_PSM_CT16, kTestBase, false,
                                    0x0001u, kInitialDepth, 0x80u);
            t.Equals(ct16ZeroPass.framebuffer, 0xA8C2u,
                     "DATM=0 should accept a clear CT16 alpha bit");

            const GsPixelTestResult ct16OneFail =
                drawGsPixelForTests(GS_PSM_CT16, kTestBase, false,
                                    0x8001u, kInitialDepth, 0x80u);
            t.Equals(ct16OneFail.framebuffer, 0x8001u,
                     "DATM=0 should reject a set CT16 alpha bit");
            t.Equals(ct16OneFail.depth, kInitialDepth,
                     "a failing CT16 DATE should reject depth");

            const GsPixelTestResult ct16OnePass =
                drawGsPixelForTests(GS_PSM_CT16, kTestBase | (1ull << 15), false,
                                    0x8001u, kInitialDepth, 0x80u);
            t.Equals(ct16OnePass.framebuffer, 0xA8C2u,
                     "DATM=1 should accept a set CT16 alpha bit");

            const GsPixelTestResult ct24DatmZero =
                drawGsPixelForTests(GS_PSM_CT24, kTestBase, false,
                                    0x00030201u, kInitialDepth, 0x80u);
            const GsPixelTestResult ct24DatmOne =
                drawGsPixelForTests(GS_PSM_CT24, kTestBase | (1ull << 15), false,
                                    0x00030201u, kInitialDepth, 0x80u);
            t.Equals(ct24DatmZero.framebuffer, 0x00563412u,
                     "CT24 DATE should pass for DATM=0");
            t.Equals(ct24DatmOne.framebuffer, 0x00563412u,
                     "CT24 DATE should pass for DATM=1");
            t.Equals(ct24DatmOne.depth, 0x22222222u,
                     "CT24 DATE should not block depth");
        });

        tc.Run("GS triangle fan subpixel quad fills rows without interior holes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint64_t kFrame =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (31ull << 16) |
                (0ull << 32) |
                (31ull << 48);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_TRIFAN);
            constexpr uint64_t kRgbaq =
                0xFFull |
                (0xFFull << 8) |
                (0xFFull << 16) |
                (0x80ull << 24) |
                (0x3F800000ull << 32); // q = 1.0f
            auto makeXyzf = [](uint16_t x, uint16_t y) -> uint64_t
            {
                return static_cast<uint64_t>(x) |
                       (static_cast<uint64_t>(y) << 16);
            };

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, kRgbaq);
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(102u, 102u));
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(420u, 102u));
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(420u, 420u));
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(102u, 420u));

            bool sawFilledRow = false;
            for (uint32_t y = 6u; y <= 26u; ++y)
            {
                int first = -1;
                int last = -1;
                for (uint32_t x = 6u; x <= 26u; ++x)
                {
                    const size_t offset = (static_cast<size_t>(y) * 64u + static_cast<size_t>(x)) * 4u;
                    uint32_t pixel = 0u;
                    std::memcpy(&pixel, vram.data() + offset, sizeof(pixel));
                    if ((pixel & 0x00FFFFFFu) != 0u)
                    {
                        if (first < 0)
                        {
                            first = static_cast<int>(x);
                        }
                        last = static_cast<int>(x);
                    }
                }

                if (first < 0 || last < 0)
                {
                    continue;
                }

                sawFilledRow = true;
                for (int x = first; x <= last; ++x)
                {
                    const size_t offset = (static_cast<size_t>(y) * 64u + static_cast<size_t>(x)) * 4u;
                    uint32_t pixel = 0u;
                    std::memcpy(&pixel, vram.data() + offset, sizeof(pixel));
                    if ((pixel & 0x00FFFFFFu) == 0u)
                    {
                        t.Fail("triangle fan quad should not leave interior holes within a covered row");
                        break;
                    }
                }
            }

            t.IsTrue(sawFilledRow,
                     "triangle fan quad should light at least one framebuffer row");
        });

        // MKSM: sceGsSetDefLoadImage builds libgraph's GIF packet (DBP as given) and sceGsExecLoadImage sends it with
        // the image; the private record's DBP was scaled by 8.
        tc.Run("sceGsSetDefLoadImage builds libgraph's packet and sceGsExecLoadImage uploads to its DBP", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();

            constexpr uint32_t kLpAddr = 0x4000u;
            constexpr uint32_t kSrcAddr = 0x8000u;
            constexpr uint32_t kDbp = 0x3F00u; // 64-word units: byte 0x3F0000 of GS memory
            R5900Context ctx{};
            setRegU32(ctx, 4, kLpAddr);
            setRegU32(ctx, 5, kDbp);
            setRegU32(ctx, 6, 1u);  // DBW
            setRegU32(ctx, 7, 0u);  // PSMCT32
            setRegU32(ctx, 8, 0u);  // x
            setRegU32(ctx, 9, 0u);  // y
            setRegU32(ctx, 10, 8u); // w
            setRegU32(ctx, 11, 2u); // h
            ps2_stubs::sceGsSetDefLoadImage(rdram, &ctx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(ctx, 2)), 6, "sceGsSetDefLoadImage should return the packet length");

            uint64_t q[12] = {};
            std::memcpy(q, rdram + kLpAddr, sizeof(q));
            t.Equals(q[0], 4ull | (1ull << 60), "the packet should open with a PACKED A+D tag of 4 registers");
            t.Equals(q[1], 0xEull, "the tag's register should be A+D");
            t.Equals(q[2], (static_cast<uint64_t>(kDbp) << 32) | (1ull << 48), "BITBLTBUF should hold DBP as given");
            t.Equals(q[3], static_cast<uint64_t>(GS_REG_BITBLTBUF), "the first register should be BITBLTBUF");
            t.Equals(q[6], 8ull | (2ull << 32), "TRXREG should hold the image size");
            t.Equals(q[8], 0ull, "the transfer should go from host to local memory");
            t.Equals(q[9], static_cast<uint64_t>(GS_REG_TRXDIR), "the last register should be TRXDIR");
            t.Equals(q[10], 4ull | (1ull << 15) | (2ull << 58), "the IMAGE tag should count 8x2 pixels as 4 quadwords");

            uint32_t pixels[16] = {};
            for (uint32_t i = 0; i < 16u; ++i)
            {
                pixels[i] = 0x01020304u * (i + 1u);
            }
            std::memcpy(rdram + kSrcAddr, pixels, sizeof(pixels));
            R5900Context execCtx{};
            setRegU32(execCtx, 4, kLpAddr);
            setRegU32(execCtx, 5, kSrcAddr);
            ps2_stubs::sceGsExecLoadImage(rdram, &execCtx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(execCtx, 2)), 0, "sceGsExecLoadImage should succeed");

            uint32_t first = 0u;
            std::memcpy(&first, runtime.memory().getGSVRAM() + kDbp * 256u, sizeof(first));
            t.Equals(first, pixels[0], "the image should land at DBP, in 64-word units");
        });

        // MKSM: libgraph's handlers take every argument from registers (EE ABI) and send their GIF packets with
        // libgraph's address mapping; with $t0 = $t1 = 0 (or w = h = 0) upstream read the stack, and a tag in uncached
        // or scratchpad memory was sent from the wrong place.
        tc.Run("libgraph handlers take their arguments from registers and send from the tag's own memory", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();
            constexpr uint32_t kStackAddr = 0xB00u;
            const uint32_t garbage[4] = {3u, 0x31u, 0x55u, 0x66u};
            std::memcpy(rdram + kStackAddr + 16u, garbage, sizeof(garbage));

            constexpr uint32_t kEnvAddr = 0x7000u;
            R5900Context envCtx{};
            setRegU32(envCtx, 4, kEnvAddr);
            setRegU32(envCtx, 5, 0u);   // PSMCT32
            setRegU32(envCtx, 6, 640u);
            setRegU32(envCtx, 7, 256u);
            setRegU32(envCtx, 29, kStackAddr); // ztest and zpsm 0 in $t0/$t1
            ps2_stubs::sceGsSetDefDrawEnv(rdram, &envCtx, &runtime);
            uint64_t test1 = 0u;
            uint64_t zbuf1 = 0u;
            std::memcpy(&test1, rdram + kEnvAddr + 0x70u, sizeof(test1));
            std::memcpy(&zbuf1, rdram + kEnvAddr + 0x10u, sizeof(zbuf1));
            t.Equals(test1, 0x30000ull, "ztest 0 in $t0 should give TEST_1 Z always, whatever the stack holds");
            t.Equals((zbuf1 >> 32u) & 1u, 1ull, "and a masked Z buffer");

            constexpr uint32_t kLpAddr = 0x7400u;
            R5900Context imageCtx{};
            setRegU32(imageCtx, 4, kLpAddr);
            setRegU32(imageCtx, 5, 0x100u); // DBP
            setRegU32(imageCtx, 6, 1u);     // DBW
            setRegU32(imageCtx, 7, 0u);     // PSMCT32
            setRegU32(imageCtx, 29, kStackAddr); // x, y, w, h 0 in $t0-$t3
            ps2_stubs::sceGsSetDefLoadImage(rdram, &imageCtx, &runtime);
            uint64_t bitbltbuf = 0u;
            std::memcpy(&bitbltbuf, rdram + kLpAddr + 0x10u, sizeof(bitbltbuf));
            t.Equals(bitbltbuf, (0x100ull << 32) | (1ull << 48), "BITBLTBUF should come from $a1-$a3 with w = h = 0");

            // A drawing environment tag in uncached-accelerated memory, then in the scratchpad.
            const uint64_t packet[] = {
                1ull | (1ull << 15) | (1ull << 60), 0xEull, // PACKED A+D tag, EOP, NLOOP 1
                (0x40ull | (10ull << 16)), GS_REG_FRAME_2,  // FBP 0x40
            };
            std::memcpy(rdram + 0x7800u, packet, sizeof(packet));
            R5900Context putCtx{};
            setRegU32(putCtx, 4, 0x30007800u);
            ps2_stubs::sceGsPutDrawEnv(rdram, &putCtx, &runtime);
            t.Equals(runtime.gs().getDebugSnapshot().ctx[1].frame.fbp, 0x40u, "a tag at 0x30007800 should be sent from RAM");

            uint64_t scratchPacket[4];
            std::memcpy(scratchPacket, packet, sizeof(packet));
            scratchPacket[2] = 0x48ull | (10ull << 16);
            std::memcpy(runtime.memory().getScratchpad() + 0x200u, scratchPacket, sizeof(scratchPacket));
            setRegU32(putCtx, 4, 0x70000200u);
            ps2_stubs::sceGsPutDrawEnv(rdram, &putCtx, &runtime);
            t.Equals(runtime.gs().getDebugSnapshot().ctx[1].frame.fbp, 0x48u, "a tag at 0x70000200 should be sent from the scratchpad");
        });

        tc.Run("sceGsExecLoadImage and sceGsExecStoreImage roundtrip and free guest packets", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *const rdram = runtime.memory().getRDRAM();
            constexpr uint32_t kImageAddr = 0x4000u;
            constexpr uint32_t kSrcAddr = 0x5000u;
            constexpr uint32_t kDstAddr = 0x6000u;

            // MKSM: block 0x100, so that a scaled SBP (or DBP) misses the image.
            const GsImageMem image{0u, 0u, 2u, 2u, 0x100u, 1u, 0u};
            const uint8_t pixels[16] = {
                0x10u, 0x20u, 0x30u, 0x40u,
                0x50u, 0x60u, 0x70u, 0x80u,
                0x90u, 0xA0u, 0xB0u, 0xC0u,
                0xD0u, 0xE0u, 0xF0u, 0xFFu,
            };

            // MKSM: the load side takes libgraph's packet from sceGsSetDefLoadImage, the store side keeps its record.
            constexpr uint32_t kStoreImageAddr = 0x4800u;
            writeGsImageTest(rdram, kStoreImageAddr, image);
            R5900Context defCtx{};
            setRegU32(defCtx, 4, kImageAddr);
            setRegU32(defCtx, 5, 0x100u); // DBP
            setRegU32(defCtx, 6, 1u);  // DBW
            setRegU32(defCtx, 7, 0u);  // PSMCT32
            setRegU32(defCtx, 8, 0u);  // x
            setRegU32(defCtx, 9, 0u);  // y
            setRegU32(defCtx, 10, 2u); // w
            setRegU32(defCtx, 11, 2u); // h
            ps2_stubs::sceGsSetDefLoadImage(rdram, &defCtx, &runtime);
            std::memcpy(rdram + kSrcAddr, pixels, sizeof(pixels));

            R5900Context loadCtx{};
            setRegU32(loadCtx, 4, kImageAddr);
            setRegU32(loadCtx, 5, kSrcAddr);
            ps2_stubs::sceGsExecLoadImage(rdram, &loadCtx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(loadCtx, 2)), 0,
                     "sceGsExecLoadImage should succeed for a simple CT32 upload");
            uint64_t loadTag = 0u;
            std::memcpy(&loadTag, rdram + runtime.guestHeapBase(), sizeof(loadTag));
            t.Equals(loadTag, 0x1000000000000004ull,
                     "sceGsExecLoadImage should copy libgraph's packed A+D GIF tag into guest RAM");
            uint64_t loadReg1 = 0u;
            uint64_t loadReg2 = 0u;
            uint64_t loadReg3 = 0u;
            uint64_t loadReg4 = 0u;
            std::memcpy(&loadReg1, rdram + runtime.guestHeapBase() + 24u, sizeof(loadReg1));
            std::memcpy(&loadReg2, rdram + runtime.guestHeapBase() + 40u, sizeof(loadReg2));
            std::memcpy(&loadReg3, rdram + runtime.guestHeapBase() + 56u, sizeof(loadReg3));
            std::memcpy(&loadReg4, rdram + runtime.guestHeapBase() + 72u, sizeof(loadReg4));
            t.Equals(loadReg1, 0x50ull, "sceGsExecLoadImage should encode BITBLTBUF as A+D register 0x50");
            t.Equals(loadReg2, 0x51ull, "sceGsExecLoadImage should encode TRXPOS as A+D register 0x51");
            t.Equals(loadReg3, 0x52ull, "sceGsExecLoadImage should encode TRXREG as A+D register 0x52");
            t.Equals(loadReg4, 0x53ull, "sceGsExecLoadImage should encode TRXDIR as A+D register 0x53");
            expectGuestHeapReusable(t, runtime,
                                    "sceGsExecLoadImage should free its temporary GIF packet");

            R5900Context storeCtx{};
            setRegU32(storeCtx, 4, kStoreImageAddr);
            setRegU32(storeCtx, 5, kDstAddr);
            ps2_stubs::sceGsExecStoreImage(rdram, &storeCtx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(storeCtx, 2)), 0,
                     "sceGsExecStoreImage should succeed for a matching CT32 readback");
            uint64_t storeTag = 0u;
            std::memcpy(&storeTag, rdram + runtime.guestHeapBase(), sizeof(storeTag));
            t.Equals(storeTag, 0x1000000000008004ull,
                     "sceGsExecStoreImage should populate the packed A+D GIF tag in guest RAM");
            uint64_t storeReg1 = 0u;
            uint64_t storeReg2 = 0u;
            uint64_t storeReg3 = 0u;
            uint64_t storeReg4 = 0u;
            std::memcpy(&storeReg1, rdram + runtime.guestHeapBase() + 24u, sizeof(storeReg1));
            std::memcpy(&storeReg2, rdram + runtime.guestHeapBase() + 40u, sizeof(storeReg2));
            std::memcpy(&storeReg3, rdram + runtime.guestHeapBase() + 56u, sizeof(storeReg3));
            std::memcpy(&storeReg4, rdram + runtime.guestHeapBase() + 72u, sizeof(storeReg4));
            t.Equals(storeReg1, 0x50ull, "sceGsExecStoreImage should encode BITBLTBUF as A+D register 0x50");
            t.Equals(storeReg2, 0x51ull, "sceGsExecStoreImage should encode TRXPOS as A+D register 0x51");
            t.Equals(storeReg3, 0x52ull, "sceGsExecStoreImage should encode TRXREG as A+D register 0x52");
            t.Equals(storeReg4, 0x53ull, "sceGsExecStoreImage should encode TRXDIR as A+D register 0x53");
            expectGuestHeapReusable(t, runtime,
                                    "sceGsExecStoreImage should free its temporary GIF packet");

            bool roundtripOk = true;
            size_t mismatchIndex = 0u;
            for (size_t i = 0; i < sizeof(pixels); ++i)
            {
                if (rdram[kDstAddr + i] != pixels[i])
                {
                    roundtripOk = false;
                    mismatchIndex = i;
                    break;
                }
            }
            if (!roundtripOk)
            {
                t.Fail("sceGsExecLoadImage/sceGsExecStoreImage should roundtrip CT32 pixel data "
                       "(first mismatch at byte " + std::to_string(mismatchIndex) +
                       ", got " + std::to_string(rdram[kDstAddr + mismatchIndex]) +
                       ", expected " + std::to_string(pixels[mismatchIndex]) + ")");
            }
        });

        tc.Run("sceGifPkRefLoadImage seeds A+D GIFtag nloop once (no double-count)", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            PS2Runtime runtime;
            R5900Context ctx{};

            constexpr uint32_t stateAddr = 0x1000u;
            constexpr uint32_t baseAddr = 0x2000u;
            constexpr uint32_t spAddr = 0x8000u;

            setRegU32(ctx, 4, stateAddr);
            setRegU32(ctx, 5, baseAddr);
            ps2_stubs::sceGifPkInit(rdram.data(), &ctx, &runtime);

            setRegU32(ctx, 29, spAddr);
            const uint32_t width = 16u;
            const uint32_t height = 1u;
            std::memcpy(rdram.data() + spAddr, &width, sizeof(width));
            std::memcpy(rdram.data() + spAddr + 8u, &height, sizeof(height));

            const uint32_t dbp = 0x3fc0u;
            const uint32_t dpsm = 0u;
            const uint32_t dbw = 1u;
            const uint32_t dataAddr = 0u;
            const uint32_t dsax = 0u;
            const uint32_t dsay = 0u;

            setRegU32(ctx, 4, stateAddr);
            setRegU32(ctx, 5, dbp);
            setRegU32(ctx, 6, dpsm);
            setRegU32(ctx, 7, dbw);
            setRegU32(ctx, 8, dataAddr);
            setRegU32(ctx, 9, 0u); // qwcRemaining: setup only, no image body
            setRegU32(ctx, 10, dsax);
            setRegU32(ctx, 11, dsay);
            ps2_stubs::sceGifPkRefLoadImage(rdram.data(), &ctx, &runtime);

            uint64_t tagLo = 0u;
            uint64_t tagHi = 0u;
            std::memcpy(&tagLo, rdram.data() + baseAddr + 16u, sizeof(tagLo));
            std::memcpy(&tagHi, rdram.data() + baseAddr + 24u, sizeof(tagHi));
            t.Equals(tagLo, static_cast<uint64_t>(0x1000000000000004ULL),
                      "header GIFtag lo must be nloop=4 nreg=1 A+D eop=0 (double-count would give ...0008)");
            t.Equals(tagHi, static_cast<uint64_t>(0xEULL),
                      "header GIFtag hi must be A+D register descriptor 0xE");

            uint64_t reg1Desc = 0u;
            uint64_t reg2Desc = 0u;
            uint64_t reg3Desc = 0u;
            uint64_t reg4Desc = 0u;
            std::memcpy(&reg1Desc, rdram.data() + baseAddr + 32u + 0u * 16u + 8u, sizeof(reg1Desc));
            std::memcpy(&reg2Desc, rdram.data() + baseAddr + 32u + 1u * 16u + 8u, sizeof(reg2Desc));
            std::memcpy(&reg3Desc, rdram.data() + baseAddr + 32u + 2u * 16u + 8u, sizeof(reg3Desc));
            std::memcpy(&reg4Desc, rdram.data() + baseAddr + 32u + 3u * 16u + 8u, sizeof(reg4Desc));
            t.Equals(reg1Desc, static_cast<uint64_t>(0x50ULL), "first register qword should be BITBLTBUF (0x50)");
            t.Equals(reg2Desc, static_cast<uint64_t>(0x51ULL), "second register qword should be TRXPOS (0x51)");
            t.Equals(reg3Desc, static_cast<uint64_t>(0x52ULL), "third register qword should be TRXREG (0x52)");
            t.Equals(reg4Desc, static_cast<uint64_t>(0x53ULL), "fourth register qword should be TRXDIR (0x53)");

            uint64_t reg1Payload = 0u;
            uint64_t reg2Payload = 0u;
            uint64_t reg3Payload = 0u;
            uint64_t reg4Payload = 0u;
            std::memcpy(&reg1Payload, rdram.data() + baseAddr + 32u + 0u * 16u + 0u, sizeof(reg1Payload));
            std::memcpy(&reg2Payload, rdram.data() + baseAddr + 32u + 1u * 16u + 0u, sizeof(reg2Payload));
            std::memcpy(&reg3Payload, rdram.data() + baseAddr + 32u + 2u * 16u + 0u, sizeof(reg3Payload));
            std::memcpy(&reg4Payload, rdram.data() + baseAddr + 32u + 3u * 16u + 0u, sizeof(reg4Payload));
            // BITBLTBUF: dbp=0x3fc0 (bits 32-45), dbw=1 (bits 48-53), dpsm=0 (bits 56-61).
            t.Equals(reg1Payload, static_cast<uint64_t>(0x00013FC000000000ULL),
                      "BITBLTBUF payload must encode dbp=0x3fc0, dbw=1, dpsm=0");
            // TRXPOS: dsax=0, dsay=0.
            t.Equals(reg2Payload, static_cast<uint64_t>(0x0ULL),
                      "TRXPOS payload must encode dsax=0, dsay=0");
            // TRXREG: width=16 (bits 0-31), height=1 (bits 32-63).
            t.Equals(reg3Payload, static_cast<uint64_t>(0x0000000100000010ULL),
                      "TRXREG payload must encode width=16, height=1");
            // TRXDIR: host-to-local transfer, dir=0.
            t.Equals(reg4Payload, static_cast<uint64_t>(0x0ULL),
                      "TRXDIR payload must encode dir=0 (host-to-local)");
        });

        // MKSM: sceGsPutDrawEnv takes the GIF tag in front of a drawing environment and sends the tag with its NLOOP
        // register pairs (both contexts), not 8 pairs read from the tag itself.
        tc.Run("sceGsPutDrawEnv sends the GIF tag with all of its register pairs", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();

            constexpr uint32_t kTagAddr = 0x4000u;
            const uint64_t packet[] = {
                10ull | (1ull << 15) | (1ull << 60), 0xEull, // PACKED A+D tag, EOP, NLOOP 10
                (10ull << 16), GS_REG_FRAME_1,               // FBP 0, FBW 10
                0ull, GS_REG_ZBUF_1,
                (0x6C00ull | (0x7800ull << 32)), GS_REG_XYOFFSET_1,
                ((639ull << 16) | (255ull << 48)), GS_REG_SCISSOR_1,
                1ull, GS_REG_PRMODECONT,
                1ull, GS_REG_COLCLAMP,
                0ull, GS_REG_DTHE,
                0x3000Bull, GS_REG_TEST_1,                   // ATE, ATST GEQUAL, ZTE, ZTST ALWAYS
                (0x50ull | (10ull << 16)), GS_REG_FRAME_2,   // FBP 0x50, FBW 10
                0x30000ull, GS_REG_TEST_2,
            };
            std::memcpy(rdram + kTagAddr, packet, sizeof(packet));

            R5900Context ctx{};
            setRegU32(ctx, 4, kTagAddr);
            ps2_stubs::sceGsPutDrawEnv(rdram, &ctx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(ctx, 2)), 0, "sceGsPutDrawEnv should succeed");

            const GSDebugSnapshot snap = runtime.gs().getDebugSnapshot();
            t.Equals(snap.ctx[0].frame.fbw, 10u, "FRAME_1 should come from the first pair after the tag");
            t.Equals(snap.ctx[0].test, 0x3000Bull, "TEST_1, the eighth pair, should reach the GS");
            t.Equals(snap.ctx[1].frame.fbp, 0x50u, "FRAME_2 should reach the GS (context 2 of the environment)");
            t.Equals(snap.ctx[1].test, 0x30000ull, "TEST_2, the last pair (NLOOP 10), should reach the GS");
        });

        // MKSM: sceGsSetDefClear fills libgraph's clear: six A+D pairs, b, a and z from the stack (EE ABI).
        tc.Run("sceGsSetDefClear writes libgraph's six clear pairs and returns 6", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();

            constexpr uint32_t kClearAddr = 0x6000u;
            constexpr uint32_t kStackAddr = 0xA00u;
            const uint64_t stackArgs[3] = {0x30u, 0x80u, 0x1234u}; // b, a, z in 8-byte slots
            std::memcpy(rdram + kStackAddr, stackArgs, sizeof(stackArgs));

            R5900Context ctx{};
            setRegU32(ctx, 4, kClearAddr);
            setRegU32(ctx, 5, 1u);     // ztest: ALWAYS
            setRegU32(ctx, 6, 0x6C0u); // x
            setRegU32(ctx, 7, 0x780u); // y
            setRegU32(ctx, 8, 640u);   // w
            setRegU32(ctx, 9, 256u);   // h
            setRegU32(ctx, 10, 0x10u); // r
            setRegU32(ctx, 11, 0x20u); // g
            setRegU32(ctx, 29, kStackAddr);
            ps2_stubs::sceGsSetDefClear(rdram, &ctx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(ctx, 2)), 6, "sceGsSetDefClear should return its 6 quadwords");

            uint64_t q[12] = {};
            std::memcpy(q, rdram + kClearAddr, sizeof(q));
            t.Equals(q[0], 0x30000ull, "the clear should first let every pixel through the Z test");
            t.Equals(q[1], static_cast<uint64_t>(GS_REG_TEST_1), "the first pair should be TEST_1");
            t.Equals(q[2], 6ull, "the clear should be a sprite");
            t.Equals(q[3], static_cast<uint64_t>(GS_REG_PRIM), "the second pair should be PRIM");
            t.Equals(q[4], 0x80302010ull | (0x3F800000ull << 32), "RGBAQ should hold r, g, b, a and Q 1.0");
            t.Equals(q[5], static_cast<uint64_t>(GS_REG_RGBAQ), "the third pair should be RGBAQ");
            t.Equals(q[6], (0x6C0ull << 4) | ((0x780ull << 4) << 16) | (0x1234ull << 32),
                     "the first corner should be (x, y) at depth z");
            t.Equals(q[8], ((0x6C0ull + 640ull) << 4) | (((0x780ull + 256ull) << 4) << 16) | (0x1234ull << 32),
                     "the second corner should be (x + w, y + h) at depth z");
            t.Equals(q[9], static_cast<uint64_t>(GS_REG_XYZ2), "the corners should be XYZ2");
            t.Equals(q[10], (1ull << 17) | 0x10000ull, "TEST_1 should then come from ztest");
            t.Equals(q[11], static_cast<uint64_t>(GS_REG_TEST_1), "the last pair should be TEST_1");
        });

        // MKSM: sceGsSetDefDBuff takes ztest, zpsm and clear from $t0-$t2, counts and fills the clears, puts the
        // second buffer after the first, and sceGsSwapDBuff sends the drawing environment with its clear.
        tc.Run("sceGsSetDefDBuff takes its last arguments from t0-t2 and sceGsSwapDBuff runs the clear", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();

            R5900Context resetCtx{};
            setRegU32(resetCtx, 4, 0u); // reset
            setRegU32(resetCtx, 5, 1u); // interlaced
            setRegU32(resetCtx, 6, 3u); // PAL
            setRegU32(resetCtx, 7, 1u); // frame mode
            ps2_stubs::sceGsResetGraph(rdram, &resetCtx, &runtime);

            constexpr uint32_t kEnvAddr = 0x5000u;
            constexpr uint32_t kStackAddr = 0x900u;
            std::memset(rdram + kStackAddr, 0xCD, 0x40u); // the caller's frame, not arguments
            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);    // PSMCT32
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 256u);
            setRegU32(ctx, 8, 2u);    // ztest: GEQUAL
            setRegU32(ctx, 9, 0x31u); // zpsm: PSMZ24
            setRegU32(ctx, 10, 1u);   // clear
            setRegU32(ctx, 29, kStackAddr);
            ps2_stubs::sceGsSetDefDBuff(rdram, &ctx, &runtime);

            const auto at = [&](uint32_t offset)
            {
                uint64_t value = 0u;
                std::memcpy(&value, rdram + kEnvAddr + offset, sizeof(value));
                return value;
            };
            // 640x256 PSMCT32 is 10 x 8 pages; two buffers, so the Z buffer is at page 160 and buffer 1 at page 80.
            t.Equals(at(0x50u) & 0x7FFFu, 14ull, "giftag0 should count the 8 drawing pairs and the 6 of the clear");
            t.Equals(at(0x140u) & 0x7FFFu, 14ull, "giftag1 should count the 8 drawing pairs and the 6 of the clear");
            t.Equals(at(0x38u) & 0x1FFu, 80ull, "disp[1] should show the second buffer");
            t.Equals(at(0x60u) & 0x1FFu, 80ull, "draw0 should draw into the second buffer");
            t.Equals(at(0x150u) & 0x1FFu, 0ull, "draw1 should draw into the first buffer");
            t.Equals(at(0x70u), 160ull | (1ull << 24), "ZBUF_1 should hold the Z buffer page and PSMZ24, unmasked");
            t.Equals(at(0xD0u), (2ull << 17) | 0x10000ull, "TEST_1 should come from ztest in t0");
            t.Equals(at(0xE0u + 0x28u), static_cast<uint64_t>(GS_REG_RGBAQ), "clear0 should be filled");
            t.Equals(at(0x1D0u + 0x28u), static_cast<uint64_t>(GS_REG_RGBAQ), "clear1 should be filled");

            // The game sets the clear colour in clear0's RGBAQ; swapping to buffer 0 then clears draw0's frame.
            const uint64_t rgbaq = 0x80402010ull | (0x3F800000ull << 32);
            std::memcpy(rdram + kEnvAddr + 0xE0u + 0x20u, &rgbaq, sizeof(rgbaq));
            uint8_t *vram = runtime.memory().getGSVRAM();
            std::memset(vram + 80u * 8192u, 0xAB, 16u);
            R5900Context swapCtx{};
            setRegU32(swapCtx, 4, kEnvAddr);
            setRegU32(swapCtx, 5, 0u);
            ps2_stubs::sceGsSwapDBuff(rdram, &swapCtx, &runtime);

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram + 80u * 8192u, sizeof(pixel));
            t.Equals(pixel, 0x80402010u, "sceGsSwapDBuff should run buffer 0's clear in the frame draw0 draws into");
            const GSDebugSnapshot snap = runtime.gs().getDebugSnapshot();
            t.Equals(snap.ctx[0].frame.fbp, 80u, "FRAME_1 should be draw0's");
            t.Equals(snap.ctx[0].test, (2ull << 17) | 0x10000ull, "the clear should restore draw0's TEST_1");
        });

        // MKSM: field rendering is shown as the TV picture: the displayed field and the one before it woven at twice the
        // height, in the order that combs least, each row blended with its neighbours. a game draws every other
        // field half a line lower in its own vertices; shown one after the other, the picture moved a line every frame.
        // MKSM: a 2x field of paraLLEl-GS's field-aware scanout keeps its own rows (the even ones), which the weave
        // then interleaves as at 1x: the woven high-resolution picture (PS2X_GS_RESOLUTION=2).
        tc.Run("texture names are made as PCSX2's replacement packs name them", [](TestCase &t)
        {
            using namespace GSTextureHash;
            std::vector<uint8_t> vram(kVramSize);
            for (size_t i = 0; i < vram.size(); ++i)
                vram[i] = uint8_t((i * 2654435761u) >> 13);

            // The block order and the texel addresses agree with the runtime's swizzle helpers.
            Layout l32{}, l8{}, l4{};
            t.IsTrue(layoutOf(PSM_CT32, l32) && layoutOf(PSM_T8, l8) && layoutOf(PSM_T4, l4), "layouts");
            for (uint32_t y = 0; y < 96; y += 3)
                for (uint32_t x = 0; x < 200; x += 5)
                {
                    t.Equals(addressCT32(l32, 64, 4, x, y), GSPSMCT32::addrPSMCT32(64, 4, x, y), "CT32 address");
                    const Tex0 t8{96, 4, PSM_T8, 8, 7, 0, 0, 0, 0, 0};
                    t.Equals(uint32_t(readIndex(vram.data(), l8, t8, x, y)),
                             uint32_t(vram[GSPSMT8::addrPSMT8(96, 4, x, y)]), "T8 index");
                    const Tex0 t4{128, 4, PSM_T4, 8, 8, 0, 0, 0, 0, 0};
                    const uint32_t nibble = GSPSMT4::addrPSMT4(128, 4, x, y);
                    t.Equals(uint32_t(readIndex(vram.data(), l4, t4, x, y)),
                             uint32_t((vram[nibble / 2] >> ((nibble & 1) * 4)) & 15), "T4 index");
                }

            // A T8 texture of whole blocks hashes its 256-byte blocks in block-row order.
            const Tex0 tex = Tex0::decode((uint64_t(PSM_T8) << 20) | (uint64_t(2) << 14) | 32 |
                                          (uint64_t(6) << 26) | (uint64_t(6) << 30));
            std::vector<uint8_t> blocks;
            for (uint32_t by = 0; by < 4; ++by)
                for (uint32_t bx = 0; bx < 4; ++bx)
                {
                    const uint32_t at = GSPSMT8::addrPSMT8(32, 2, bx * 16, by * 16) & ~255u;
                    blocks.insert(blocks.end(), vram.begin() + at, vram.begin() + at + 256);
                }
            t.Equals(textureHash(vram.data(), tex), XXH3_64bits(blocks.data(), blocks.size()), "T8 block hash");

            // A T8 palette in CSM1: entry i is stored at the picture position with bits 3 and 4 swapped.
            const Tex0 clut = Tex0::decode(uint64_t(PSM_T8) << 20 | uint64_t(500) << 37 | uint64_t(1) << 61);
            for (uint32_t p = 0; p < 256; ++p)
                std::memcpy(vram.data() + GSPSMCT32::addrPSMCT32(500, 1, p & 15, p >> 4), &p, 4);
            std::vector<uint32_t> entries;
            t.IsTrue(palette(vram.data(), clut, clut, entries) && entries.size() == 256, "T8 palette");
            t.Equals(entries[8], 16u, "entry 8 is stored at 16");
            t.Equals(entries[16], 8u, "entry 16 is stored at 8");
            t.Equals(entries[0x4A], 0x52u, "entry 0x4A is stored at 0x52");

            t.Equals(name(0x09f11a50d23392b3ull, 0, 0x2a80, false), std::string("9f11a50d23392b3-00002a80"),
                     "name without palette");
            t.Equals(name(0x1057799f073a653bull, 0x81654b014d87c68aull, 0x2653, true),
                     std::string("1057799f073a653b-81654b014d87c68a-00002653"), "name with palette");
        });

        // MKSM: more of the texture names' cases, as PCSX2 reads them (HashTextureLevel: whole blocks are hashed raw,
        // a texture smaller than a block is unswizzled first; GSClut: CSA, the T4 palette, CT24 palettes keep all 32 bits).
        tc.Run("texture hashes: CT32 and T4 blocks, small textures, palettes with CSA", [](TestCase &t)
        {
            using namespace GSTextureHash;
            std::vector<uint8_t> vram(kVramSize);
            for (size_t i = 0; i < vram.size(); ++i)
                vram[i] = uint8_t((i * 2654435761u) >> 11);

            // CT32 64x32 (a whole page, 8x4 blocks), TBW 1: the blocks in block-row order, from the swizzle helpers
            const Tex0 ct32 = Tex0::decode((uint64_t(PSM_CT32) << 20) | (uint64_t(1) << 14) | 64 | (uint64_t(6) << 26) |
                                           (uint64_t(5) << 30));
            std::vector<uint8_t> blocks;
            for (uint32_t by = 0; by < 4; ++by)
                for (uint32_t bx = 0; bx < 8; ++bx)
                {
                    const uint32_t at = GSPSMCT32::addrPSMCT32(64, 1, bx * 8, by * 8) & ~255u;
                    blocks.insert(blocks.end(), vram.begin() + at, vram.begin() + at + 256);
                }
            t.Equals(textureHash(vram.data(), ct32), XXH3_64bits(blocks.data(), blocks.size()), "CT32 block hash");

            // T4 128x64, TBW 2 (one page wide of 128): the 32x16 blocks, 4 by 4
            const Tex0 t4 = Tex0::decode((uint64_t(PSM_T4) << 20) | (uint64_t(2) << 14) | 128 | (uint64_t(7) << 26) |
                                         (uint64_t(6) << 30));
            blocks.clear();
            for (uint32_t by = 0; by < 4; ++by)
                for (uint32_t bx = 0; bx < 4; ++bx)
                {
                    const uint32_t nibble = GSPSMT4::addrPSMT4(128, 2, bx * 32, by * 16);
                    const uint32_t at = (nibble / 2) & ~255u;
                    blocks.insert(blocks.end(), vram.begin() + at, vram.begin() + at + 256);
                }
            t.Equals(textureHash(vram.data(), t4), XXH3_64bits(blocks.data(), blocks.size()), "T4 block hash");

            // T8 8x8 (smaller than a 16x16 block): the indices row by row, one byte each, not the block's 256 bytes
            const Tex0 small8 = Tex0::decode((uint64_t(PSM_T8) << 20) | (uint64_t(1) << 14) | 160 | (uint64_t(3) << 26) |
                                             (uint64_t(3) << 30));
            std::vector<uint8_t> indices;
            for (uint32_t y = 0; y < 8; ++y)
                for (uint32_t x = 0; x < 8; ++x)
                    indices.push_back(vram[GSPSMT8::addrPSMT8(160, 1, x, y)]);
            t.Equals(textureHash(vram.data(), small8), XXH3_64bits(indices.data(), indices.size()), "small T8 hash");
            // the padding of the block does not matter
            std::vector<uint8_t> other = vram;
            for (uint32_t y = 8; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x)
                    other[GSPSMT8::addrPSMT8(160, 1, x, y)] ^= 0x5A;
            t.Equals(textureHash(other.data(), small8), textureHash(vram.data(), small8), "padding is skipped");

            // CT32 4x4 (smaller than 8x8): four bytes a texel
            const Tex0 small32 = Tex0::decode((uint64_t(PSM_CT32) << 20) | (uint64_t(1) << 14) | 200 | (uint64_t(2) << 26) |
                                              (uint64_t(2) << 30));
            std::vector<uint8_t> texels;
            for (uint32_t y = 0; y < 4; ++y)
                for (uint32_t x = 0; x < 4; ++x)
                {
                    const uint32_t at = GSPSMCT32::addrPSMCT32(200, 1, x, y);
                    texels.insert(texels.end(), vram.begin() + at, vram.begin() + at + 4);
                }
            t.Equals(textureHash(vram.data(), small32), XXH3_64bits(texels.data(), texels.size()), "small CT32 hash");

            // T8 palette with CSA: group g of the texture reads stored group min(g + CSA, 15)
            const Tex0 clut = Tex0::decode(uint64_t(PSM_T8) << 20 | uint64_t(700) << 37 | uint64_t(1) << 61);
            for (uint32_t p = 0; p < 256; ++p)
            {
                const uint32_t word = p | 0xAB000000u; // CT24 palettes keep the whole word
                std::memcpy(vram.data() + GSPSMCT32::addrPSMCT32(700, 1, p & 15, p >> 4), &word, 4);
            }
            const Tex0 withCsa = Tex0::decode(uint64_t(PSM_T8) << 20 | uint64_t(700) << 37 | uint64_t(3) << 56);
            std::vector<uint32_t> entries;
            t.IsTrue(palette(vram.data(), clut, withCsa, entries) && entries.size() == 256, "T8 palette with CSA");
            t.Equals(entries[0], 0xAB000000u | 0x28u, "group 0 reads stored group 3 (index 0x30, bits 3 and 4 swapped: 0x28)");
            t.Equals(entries[8], 0xAB000000u | 0x38u, "entry 8 of it: index 0x38 stays (both bits set)");
            t.Equals(entries[16], 0xAB000000u | 0x40u, "group 1 reads stored group 4");
            t.Equals(entries[16 * 13], 0xAB000000u | 0xE8u, "group 13 clamps to the last group (0xF0 swapped: 0xE8)");
            t.Equals(entries[255], 0xAB000000u | 0xFFu, "the last entry");
            Tex0 ct24 = clut;
            ct24.cpsm = PSM_CT24;
            t.IsTrue(palette(vram.data(), ct24, withCsa, entries), "a CT24 palette is read as CT32");

            // T4 palette: 16 entries, an 8x2 picture; the texture's CSA does not move it
            const Tex0 clut4 = Tex0::decode(uint64_t(PSM_T4) << 20 | uint64_t(700) << 37 | uint64_t(1) << 61);
            t.IsTrue(palette(vram.data(), clut4, clut4, entries) && entries.size() == 16, "T4 palette");
            t.Equals(entries[9], 0xAB000000u | 0x11u, "T4 entry 9 is the second row's second pixel (picture position 0x11)");
            t.Equals(paletteHash(entries), XXH3_64bits(entries.data(), 64), "palette hash covers all entries");

            // the name's bits: PSM, TW, TH
            t.Equals(bits(t4), uint32_t(PSM_T4 | (7u << 6) | (6u << 10)), "bits");
        });

        // MKSM: the rest of PCSX2's texture names (task 24), from PCSX2's own code: the 24 and 16-bit colour textures and
        // their TEXA bits, clamp regions (-r names), mipmap chains, CT16 and CSM2 palettes. The expected values are
        // built here from the swizzle helpers and the formulas of GSBlock/GSClut, never from the header's own functions.
        tc.Run("texture names: CT24 and CT16 textures, regions, mipmap chains, 16-bit and CSM2 palettes", [](TestCase &t)
        {
            using namespace GSTextureHash;
            std::vector<uint8_t> vram(kVramSize);
            for (size_t i = 0; i < vram.size(); ++i)
                vram[i] = uint8_t((i * 2654435761u) >> 12);
            const auto put32 = [](std::vector<uint8_t> &v, uint32_t x)
            {
                for (int b = 0; b < 4; ++b)
                    v.push_back(uint8_t(x >> (8 * b)));
            };
            // Expand16to32 written out: RGB555 to the top of each byte, alpha TA1 when bit 15 is set, else TA0, 0 for a
            // colour 0 with AEM.
            const auto exp16 = [](uint32_t c, uint32_t ta0, uint32_t ta1, uint32_t aem)
            {
                const uint32_t r = (c & 31) << 3, g = ((c >> 5) & 31) << 3, b = ((c >> 10) & 31) << 3;
                uint32_t a = (c & 0x8000) ? ta1 : ta0;
                if (aem && c == 0)
                    a = 0;
                return r | g << 8 | b << 16 | a << 24;
            };
            const auto half = [&](uint32_t at) { return uint32_t(vram[at]) | uint32_t(vram[at + 1]) << 8; };
            const auto word = [&](uint32_t at) { return half(at) | half(at + 2) << 16; };

            // CT16: 32x16 (2x2 blocks of 16x8), hashed as the expanded RGBA texels, not the raw blocks
            const uint64_t texaBits = 0x20ull | (uint64_t(1) << 15) | (uint64_t(0x7f) << 32); // TA0 0x20, AEM, TA1 0x7f
            const Texa texa = Texa::decode(texaBits);
            t.Equals(texa.ta0, 0x20u, "TA0");
            t.Equals(texa.aem, 1u, "AEM");
            t.Equals(texa.ta1, 0x7fu, "TA1");
            const Tex0 ct16 = Tex0::decode((uint64_t(PSM_CT16) << 20) | (uint64_t(1) << 14) | 96 | (uint64_t(5) << 26) |
                                           (uint64_t(4) << 30));
            std::vector<uint8_t> texels;
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 32; ++x)
                    put32(texels, exp16(half(GSPSMCT16::addrPSMCT16(96, 1, x, y)), 0x20, 0x7f, 1));
            t.Equals(textureHash(vram.data(), ct16, texa), XXH3_64bits(texels.data(), texels.size()), "CT16 expanded hash");
            const Tex0 ct16s = Tex0::decode((uint64_t(PSM_CT16S) << 20) | (uint64_t(1) << 14) | 96 | (uint64_t(5) << 26) |
                                            (uint64_t(4) << 30));
            texels.clear();
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 32; ++x)
                    put32(texels, exp16(half(GSPSMCT16::addrPSMCT16S(96, 1, x, y)), 0x20, 0x7f, 1));
            t.Equals(textureHash(vram.data(), ct16s, texa), XXH3_64bits(texels.data(), texels.size()), "CT16S expanded hash");
            t.IsTrue(textureHash(vram.data(), ct16, texa) != textureHash(vram.data(), ct16, Texa()), "TEXA changes the hash");
            // smaller than a block (8x4): the same expansion
            const Tex0 small16 = Tex0::decode((uint64_t(PSM_CT16) << 20) | (uint64_t(1) << 14) | 400 | (uint64_t(3) << 26) |
                                              (uint64_t(2) << 30));
            texels.clear();
            for (uint32_t y = 0; y < 4; ++y)
                for (uint32_t x = 0; x < 8; ++x)
                    put32(texels, exp16(half(GSPSMCT16::addrPSMCT16(400, 1, x, y)), 0, 0, 0));
            t.Equals(textureHash(vram.data(), small16), XXH3_64bits(texels.data(), texels.size()), "small CT16");

            // CT24: the colour's 24 bits and TA0 (0 for the colour 0 with AEM); a 16x8 texture of 2x1 blocks
            const Tex0 ct24 = Tex0::decode((uint64_t(PSM_CT24) << 20) | (uint64_t(1) << 14) | 700 | (uint64_t(4) << 26) |
                                           (uint64_t(3) << 30));
            const uint32_t zeroAt = GSPSMCT32::addrPSMCT32(700, 1, 3, 2);
            std::memset(vram.data() + zeroAt, 0, 3); // a black colour: the high byte is not part of CT24
            texels.clear();
            for (uint32_t y = 0; y < 8; ++y)
                for (uint32_t x = 0; x < 16; ++x)
                {
                    const uint32_t c = word(GSPSMCT32::addrPSMCT32(700, 1, x, y)) & 0xffffff;
                    put32(texels, c | (c == 0 ? 0u : 0x20u << 24));
                }
            t.Equals(textureHash(vram.data(), ct24, texa), XXH3_64bits(texels.data(), texels.size()), "CT24 hash with AEM");
            vram[zeroAt + 3] ^= 0xff; // the unused byte does not matter
            t.Equals(textureHash(vram.data(), ct24, texa), XXH3_64bits(texels.data(), texels.size()), "CT24 high byte is ignored");

            // the name's bits carry TEXA for the 24 and 16-bit formats only
            t.Equals(bits(ct16, texa), uint32_t(PSM_CT16 | (5u << 6) | (4u << 10) | (0x20u << 15) | (1u << 23) | (0x7fu << 24)),
                     "CT16 bits with TEXA");
            t.Equals(bits(ct24, texa) >> 15, (0x20u | (1u << 8) | (0x7fu << 9)), "CT24 bits keep TA1 too");
            const Tex0 ct32 = Tex0::decode((uint64_t(PSM_CT32) << 20) | (uint64_t(6) << 26) | (uint64_t(6) << 30));
            t.Equals(bits(ct32, texa), bits(ct32), "CT32 bits ignore TEXA");

            // regions: CLAMP register fields WMS/WMT (2 clamp, 3 repeat), MINU, MAXU, MINV, MAXV
            const auto clamp = [](uint64_t wms, uint64_t wmt, uint64_t minu, uint64_t maxu, uint64_t minv, uint64_t maxv)
            { return wms | wmt << 2 | minu << 4 | maxu << 14 | minv << 24 | maxv << 34; };
            const Tex0 big = Tex0::decode((uint64_t(PSM_CT32) << 20) | (uint64_t(1) << 14) | 1024 | (uint64_t(6) << 26) |
                                          (uint64_t(5) << 30)); // 64x32
            Region r = Region::fromClamp(big, clamp(2, 0, 8, 23, 0, 0));
            t.IsTrue(r.hasX() && !r.hasY() && r.minx == 8 && r.maxx == 24 && r.width() == 16, "region clamp in x");
            r = Region::fromClamp(big, clamp(0, 2, 0, 0, 4, 11));
            t.IsTrue(!r.hasX() && r.hasY() && r.miny == 4 && r.maxy == 12 && r.height() == 8, "region clamp in y");
            r = Region::fromClamp(big, clamp(2, 0, 0, 63, 0, 0));
            t.IsTrue(!r.hasX(), "a clamp region as wide as the texture is no region");
            r = Region::fromClamp(big, clamp(2, 0, 0, 100, 0, 0));
            t.IsTrue(r.hasX() && r.minx == 0 && r.maxx == 101, "a clamp region wider than TW is one (a texture of a larger one)");
            r = Region::fromClamp(big, clamp(3, 0, 0x38, 0x08, 0, 0));
            t.IsTrue(r.hasX() && r.minx == 8 && r.maxx == 0x39, "region repeat: the fixed bits are the offset, the mask the size");
            r = Region::fromClamp(big, clamp(3, 0, 0, 0x08, 0, 0));
            t.IsTrue(!r.hasX(), "region repeat with a MINU of 0 is not used");
            r = Region::fromClamp(big, clamp(1, 1, 8, 23, 4, 11));
            t.IsTrue(!r.hasX() && !r.hasY(), "plain clamp makes no region");
            Region m;
            m.minx = 8;
            m.maxx = 24;
            m.miny = 3;
            m.maxy = 4;
            const Region m1 = m.adjustForMipmap(1), m3 = m.adjustForMipmap(3);
            t.IsTrue(m1.minx == 4 && m1.maxx == 12 && m1.miny == 1 && m1.maxy == 2, "region at level 1");
            t.IsTrue(m3.minx == 1 && m3.maxx == 3 && m3.miny == 0 && m3.maxy == 1, "region at level 3 keeps one texel");

            // a CT32 64x32 texture read through the region x 8..24, y 4..12: the texels, row by row
            Region box;
            box.minx = 8;
            box.maxx = 24;
            box.miny = 4;
            box.maxy = 12;
            texels.clear();
            for (uint32_t y = 4; y < 12; ++y)
                for (uint32_t x = 8; x < 24; ++x)
                    put32(texels, word(GSPSMCT32::addrPSMCT32(1024, 1, x, y)));
            t.Equals(textureHash(vram.data(), big, Texa(), box), XXH3_64bits(texels.data(), texels.size()), "region hash");
            // a left edge inside a block (x 4..20, CT32 blocks are 8 wide): PCSX2 starts each row 4 BYTES into the
            // row expanded from x 0, so the 64 bytes hashed are texels 1 to 16, not 4 to 19
            Region skew;
            skew.minx = 4;
            skew.maxx = 20;
            skew.miny = 4;
            skew.maxy = 12;
            texels.clear();
            for (uint32_t y = 4; y < 12; ++y)
                for (uint32_t x = 1; x < 17; ++x)
                    put32(texels, word(GSPSMCT32::addrPSMCT32(1024, 1, x, y)));
            t.Equals(textureHash(vram.data(), big, Texa(), skew), XXH3_64bits(texels.data(), texels.size()),
                     "an unaligned region hashes from PCSX2's byte offset");
            // a region in y only, from row 0: PCSX2 still hashes whole blocks, the rows of blocks the region touches
            Region top;
            top.maxy = 12;
            std::vector<uint8_t> blocks;
            for (uint32_t by = 0; by < 2; ++by)
                for (uint32_t bx = 0; bx < 8; ++bx)
                {
                    const uint32_t at = GSPSMCT32::addrPSMCT32(1024, 1, bx * 8, by * 8) & ~255u;
                    blocks.insert(blocks.end(), vram.begin() + at, vram.begin() + at + 256);
                }
            t.Equals(textureHash(vram.data(), big, Texa(), top), XXH3_64bits(blocks.data(), blocks.size()),
                     "a region from the top is hashed as blocks");
            // the same from row 4: the texels of rows 4 to 11
            Region below;
            below.miny = 4;
            below.maxy = 12;
            texels.clear();
            for (uint32_t y = 4; y < 12; ++y)
                for (uint32_t x = 0; x < 64; ++x)
                    put32(texels, word(GSPSMCT32::addrPSMCT32(1024, 1, x, y)));
            t.Equals(textureHash(vram.data(), big, Texa(), below), XXH3_64bits(texels.data(), texels.size()),
                     "a region below the top is hashed as texels");

            // mipmap levels: MIPTBP1 holds TBP1/TBW1 at 0/14, TBP2/TBW2 at 20/34, TBP3/TBW3 at 40/54
            const uint64_t miptbp1 = 2000ull | (uint64_t(1) << 14) | (3000ull << 20) | (uint64_t(1) << 34) | (4000ull << 40) |
                                     (uint64_t(1) << 54);
            const uint64_t miptbp2 = 5000ull | (uint64_t(2) << 14);
            const Tex0 base = Tex0::decode((uint64_t(PSM_CT32) << 20) | (uint64_t(1) << 14) | 1500 | (uint64_t(6) << 26) |
                                           (uint64_t(6) << 30)); // 64x64
            const Tex0 l1 = mipLevelTex0(base, miptbp1, miptbp2, 1), l3 = mipLevelTex0(base, miptbp1, miptbp2, 3),
                       l4 = mipLevelTex0(base, miptbp1, miptbp2, 4), l7 = mipLevelTex0(base, miptbp1, miptbp2, 7);
            t.IsTrue(l1.tbp0 == 2000 && l1.tbw == 1 && l1.tw == 5 && l1.th == 5, "level 1");
            t.IsTrue(l3.tbp0 == 4000 && l3.tw == 3, "level 3");
            t.IsTrue(l4.tbp0 == 5000 && l4.tbw == 2 && l4.tw == 2, "level 4 comes from MIPTBP2");
            t.IsTrue(l7.tw == 0 && l7.th == 0, "TW and TH stop at 0");
            t.Equals(mipLevelTex0(base, miptbp1, miptbp2, 0).tbp0, 1500u, "level 0 is the TEX0");
            const Tex0 levels[3] = {base, l1, mipLevelTex0(base, miptbp1, miptbp2, 2)};
            blocks.clear();
            const uint32_t sizes[3] = {64, 32, 16}, tbps[3] = {1500, 2000, 3000};
            for (int lv = 0; lv < 3; ++lv)
                for (uint32_t by = 0; by < sizes[lv] / 8; ++by)
                    for (uint32_t bx = 0; bx < sizes[lv] / 8; ++bx)
                    {
                        const uint32_t at = GSPSMCT32::addrPSMCT32(tbps[lv], 1, bx * 8, by * 8) & ~255u;
                        blocks.insert(blocks.end(), vram.begin() + at, vram.begin() + at + 256);
                    }
            // TBW 1 for every level: a 64-wide base; the 32 and 16-wide levels read inside the one page of their width
            t.Equals(textureHashMips(vram.data(), levels, 3, Texa(), Region()), XXH3_64bits(blocks.data(), blocks.size()),
                     "the levels' blocks go on in one hash");
            t.IsTrue(textureHashMips(vram.data(), levels, 1, Texa(), Region()) == textureHash(vram.data(), base),
                     "one level is the plain texture hash");
            t.IsTrue(textureHashMips(vram.data(), levels, 3, Texa(), Region()) != textureHash(vram.data(), base),
                     "the chain changes the hash");

            // names with a region and a level, as GetDumpFilename writes them
            t.Equals(name(0x9f11a50d23392b3ull, 0, 0x2a80, false, 16, 8, 0), std::string("9f11a50d23392b3-r16x8-00002a80"),
                     "region name");
            t.Equals(name(0x1057799f073a653bull, 0x81654b014d87c68aull, 0x2653, true, 0, 12, 0),
                     std::string("1057799f073a653b-81654b014d87c68a-r0x12-00002653"), "palette region name (one side 0)");
            t.Equals(name(0x9f11a50d23392b3ull, 0, 0x2a80, false, 0, 0, 2), std::string("9f11a50d23392b3-00002a80-mip2"),
                     "mip name");
            t.Equals(name(0x1057799f073a653bull, 0x81654b014d87c68aull, 0x2653, true, 4, 4, 1),
                     std::string("1057799f073a653b-81654b014d87c68a-r4x4-00002653-mip1"), "palette region mip name");

            // palettes of 16-bit colours, CSM1: entries in GSClut's order (clutTableT16I8: 0 2 8 10 16 ... for the first
            // 32, the same again 32 further on). Expected positions come from emulating the SIMD shuffles of
            // WriteCLUT_T16_I8_CSM1 here (unpack of 16 and 32-bit elements), not from the header's table.
            const auto unpack = [](const std::vector<uint16_t> &a, const std::vector<uint16_t> &b, size_t w, bool high)
            {
                std::vector<uint16_t> out;
                const size_t count = 8 / w, start = high ? count / 2 : 0;
                for (size_t i = 0; i < count / 2; ++i)
                {
                    for (size_t k = 0; k < w; ++k)
                        out.push_back(a[(start + i) * w + k]);
                    for (size_t k = 0; k < w; ++k)
                        out.push_back(b[(start + i) * w + k]);
                }
                return out;
            };
            std::vector<uint16_t> shuffled(256);
            for (uint32_t i = 0; i < 32; i += 4)
            {
                std::vector<std::vector<uint16_t>> v(4, std::vector<uint16_t>(8));
                for (uint32_t k = 0; k < 4; ++k)
                    for (uint32_t e = 0; e < 8; ++e)
                        v[k][e] = uint16_t((i + k) * 8 + e);
                const auto sw = [&](size_t w, int a, int b, int c, int d)
                {
                    const auto e = v[size_t(a)], f = v[size_t(c)];
                    v[size_t(a)] = unpack(e, v[size_t(b)], w, false);
                    v[size_t(c)] = unpack(e, v[size_t(b)], w, true);
                    v[size_t(b)] = unpack(f, v[size_t(d)], w, false);
                    v[size_t(d)] = unpack(f, v[size_t(d)], w, true);
                };
                sw(1, 0, 1, 2, 3);
                sw(2, 0, 1, 2, 3);
                sw(1, 0, 2, 1, 3);
                const int order[4] = {0, 2, 1, 3};
                for (int k = 0; k < 4; ++k)
                    for (uint32_t e = 0; e < 8; ++e)
                        shuffled[(i + uint32_t(k)) * 8 + e] = v[size_t(order[k])][e];
            }
            t.IsTrue(shuffled[1] == 2 && shuffled[2] == 8 && shuffled[8] == 4 && shuffled[16] == 1 && shuffled[32] == 32,
                     "the emulated shuffle is clutTableT16I8");
            const uint32_t cbp16 = 2200;
            for (uint32_t h = 0; h < 256; ++h)
            {
                const uint32_t v = (h % 37 == 0) ? 0u : (h * 0x0123u + 0x8001u * (h & 1)) & 0xffff;
                vram[cbp16 * 256 + h * 2] = uint8_t(v);
                vram[cbp16 * 256 + h * 2 + 1] = uint8_t(v >> 8);
            }
            const Tex0 clut16 = Tex0::decode((uint64_t(PSM_T8) << 20) | (uint64_t(cbp16) << 37) | (uint64_t(PSM_CT16) << 51) |
                                             (uint64_t(1) << 61));
            std::vector<uint32_t> entries;
            t.IsTrue(paletteFull(vram.data(), clut16, clut16, texa, Texclut(), entries) && entries.size() == 256, "CT16 T8 palette");
            bool same = true;
            for (uint32_t i = 0; i < 256; ++i)
                same = same && entries[i] == exp16(half(cbp16 * 256 + shuffled[i] * 2u), 0x20, 0x7f, 1);
            t.IsTrue(same, "CT16 T8 palette entries follow the CLUT shuffle, expanded with TEXA");
            t.Equals(entries[0], 0u, "colour 0 with AEM is clear black");
            Tex0 clut4 = clut16;
            clut4.psm = PSM_T4;
            std::vector<uint32_t> entries4;
            t.IsTrue(paletteFull(vram.data(), clut4, clut4, texa, Texclut(), entries4) && entries4.size() == 16, "CT16 T4 palette");
            same = true;
            for (uint32_t i = 0; i < 16; ++i)
                same = same && entries4[i] == exp16(half(cbp16 * 256 + shuffled[i] * 2u), 0x20, 0x7f, 1);
            t.IsTrue(same, "CT16 T4 palette entries");
            // CSA moves where the entries are kept; a texture with another CSA reads entries never loaded
            Tex0 csa2 = clut4;
            csa2.csa = 2;
            t.IsTrue(paletteFull(vram.data(), csa2, csa2, texa, Texclut(), entries4), "CT16 T4 with the same CSA");
            t.IsTrue(!paletteFull(vram.data(), clut4, csa2, texa, Texclut(), entries4), "another CSA than the load is not modelled");

            // CSM2: a row of a CT16 or CT32 picture, from (COU * 16, COV), width CBW
            const Texclut tcl = Texclut::decode(uint64_t(2) | (uint64_t(1) << 6) | (uint64_t(3) << 12));
            t.IsTrue(tcl.cbw == 2 && tcl.cou == 1 && tcl.cov == 3, "TEXCLUT");
            Tex0 csm2 = clut16;
            csm2.csm = 1;
            t.IsTrue(paletteFull(vram.data(), csm2, csm2, texa, tcl, entries), "CT16 CSM2 palette");
            same = true;
            for (uint32_t i = 0; i < 256; ++i)
                same = same && entries[i] == exp16(half(GSPSMCT16::addrPSMCT16(cbp16, 2, 16 + i, 3)), 0x20, 0x7f, 1);
            t.IsTrue(same, "CT16 CSM2 entries follow the row, across pages");
            csm2.cpsm = PSM_CT16S;
            t.IsTrue(paletteFull(vram.data(), csm2, csm2, texa, tcl, entries), "CT16S CSM2 palette");
            same = true;
            for (uint32_t i = 0; i < 256; ++i)
                same = same && entries[i] == exp16(half(GSPSMCT16::addrPSMCT16S(cbp16, 2, 16 + i, 3)), 0x20, 0x7f, 1);
            t.IsTrue(same, "CT16S CSM2 entries");
            Tex0 c32 = clut16;
            c32.csm = 1;
            c32.cpsm = PSM_CT32;
            t.IsTrue(paletteFull(vram.data(), c32, c32, texa, tcl, entries), "CT32 CSM2 palette");
            same = true;
            for (uint32_t i = 0; i < 256; ++i)
                same = same && entries[i] == word(GSPSMCT32::addrPSMCT32(cbp16, 2, 16 + i, 3));
            t.IsTrue(same, "CT32 CSM2 entries are the row's words as they are");
            // a CT32 CSM2 palette with CSA 2: the 16-entry groups sit 2 up, and the last loaded group repeats
            Tex0 c32csa = c32;
            c32csa.csa = 2;
            std::vector<uint32_t> loaded = entries;
            t.IsTrue(paletteFull(vram.data(), c32csa, c32csa, texa, tcl, entries), "CT32 CSM2 palette with CSA");
            same = true;
            for (uint32_t i = 0; i < 16 * 14; ++i)
                same = same && entries[i] == loaded[i];
            t.IsTrue(same, "groups 0 to 13 are the loaded groups");
            same = true;
            for (uint32_t k = 0; k < 16; ++k)
                same = same && entries[16 * 14 + k] == loaded[16 * 13 + k] && entries[16 * 15 + k] == loaded[16 * 13 + k];
            t.IsTrue(same, "groups 14 and 15 repeat the last loaded one");
            Tex0 read0 = c32;
            read0.csa = 3;
            t.IsTrue(paletteFull(vram.data(), c32, read0, texa, tcl, entries), "a texture with a CSA above the load's");
            t.Equals(entries[0], loaded[48], "group 0 reads the loaded group 3");
        });

        tc.Run("a texture pack is indexed by the names PCSX2 gives its replacement files", [](TestCase &t)
        {
            std::string err;
            using namespace GSTexturePack;
            auto parse = [](const char *n, ReplacementName &r) { return parseReplacementName(n, r); };
            ReplacementName n;

            // palette texture, whole texture
            t.IsTrue(parse("b0533312bc9afd02-aa96aed0cd5ca2ce-00001994.png", n), "palette name parses");
            t.Equals(n.texHash, uint64_t(0xb0533312bc9afd02ull), "tex hash");
            t.Equals(n.clutHash, uint64_t(0xaa96aed0cd5ca2ceull), "clut hash");
            t.Equals(n.bits, uint32_t(0x1994), "bits");
            t.Equals(n.psm(), uint32_t(0x14), "psm");
            t.Equals(n.tw(), uint32_t(6), "tw");
            t.Equals(n.th(), uint32_t(6), "th");
            t.IsTrue(n.hasPalette && !n.hasRegion && !n.dds, "palette, no region, png");

            // direct colour: no clut field, the clut hash is 0
            t.IsTrue(parse("1f-00000d80.dds", n), "direct-colour name parses");
            t.IsTrue(!n.hasPalette && n.clutHash == 0 && n.dds && n.texHash == 0x1f, "direct colour fields");

            // regions: W x H with and without palette
            t.IsTrue(parse("b0533312bc9afd02-aa96aed0cd5ca2ce-r641x201-00001994.png", n), "region with palette");
            t.IsTrue(n.hasRegion && !n.oldRegionEncoding && n.regionWidth == 641 && n.regionHeight == 201 && n.hasPalette,
                     "region fields");
            t.IsTrue(parse("abc-r16x8-00000000.png", n), "region without palette");
            t.IsTrue(n.hasRegion && n.regionWidth == 16 && n.regionHeight == 8 && !n.hasPalette, "region no palette fields");

            // the old encoding is kept raw
            t.IsTrue(parse("abc-def-r0000000800000010-00000001.png", n), "old region with palette");
            t.IsTrue(n.oldRegionEncoding && n.hasRegion && n.hasPalette && n.oldRegionRaw == 0x0000000800000010ull, "old raw");
            t.IsTrue(parse("abc-r10-00000001.png", n), "old region without palette");
            t.IsTrue(n.oldRegionEncoding && !n.hasPalette && n.oldRegionRaw == 0x10, "old raw, no palette");
            // its size, as PCSX2's SourceRegion: min x, max x, min y, max y in 16-bit fields from the low end
            t.IsTrue(parse("abc-def-r0020000000400000-00000013.png", n), "old region 64x32");
            t.IsTrue(n.regionWidth == 64 && n.regionHeight == 32, "old region size from the max/min fields");
            // bit 14 (the old TCC) is dropped, as PCSX2's RemoveUnusedBits
            t.IsTrue(parse("abc-def-00005994.png", n) && n.bits == 0x1994u, "bit 14 cleared");

            // upper-case extension and hex digits are accepted
            t.IsTrue(parse("ABC-DEF-0000ABCD.PNG", n) && n.texHash == 0xabc && n.bits == 0xabcd, "upper case");
            t.IsTrue(parse("dir/sub\\ABC-0001.DdS", n) && n.dds, "path and mixed-case extension");

            // names that do not parse
            const char *bad[] = {"abc-00000001-mip1.png", "abc-00000001.jpg", "abc.png", "-00000001.png", "abc--00000001.png",
                                 "abc-zz-00000001.png", "abc-def-r5-r6-00000001.png", "abc-r16x-00000001.png",
                                 "abc-def-rzz-00000001.png", "abc-000000001.png", "00000000000000001-1.png",
                                 "abc-def-ghi-jkl-00000001.png", "abc-def-r1x1-00000001-mip1.png", "readme", ".png"};
            for (const char *b : bad)
                t.IsTrue(!parse(b, n), std::string("does not parse: ") + b);

            // the index: names, duplicates, ignored files, the unparsed ones counted
            PackIndex idx;
            Entry e;
            e.size = 100;
            t.IsTrue(idx.addFile("a/1-2-00000013.png", e), "add");
            t.IsTrue(!idx.addFile("b/1-2-00000013.png", e), "duplicate is not added");
            t.IsTrue(idx.addFile("1-r4x4-00000013.png", e), "region entry");
            t.IsTrue(idx.addFile("1-00000013.dds", e), "no palette entry");
            t.IsTrue(!idx.addFile("1-2-00000013-mip1.png", e), "unparsed");
            t.IsTrue(!idx.addFile("notes.txt", e), "ignored");
            t.Equals(idx.entries.size(), size_t(3), "entries");
            t.Equals(idx.filesSeen, size_t(6), "files seen");
            t.Equals(idx.duplicates, size_t(1), "duplicates");
            t.Equals(idx.unparsed, size_t(1), "unparsed");
            t.Equals(idx.ignored, size_t(1), "ignored");
            t.Equals(idx.unparsedNames.size(), size_t(1), "unparsed names");
            t.Equals(idx.unparsedNames[0], std::string("1-2-00000013-mip1.png"), "unparsed name");
            const Entry *f = idx.find(Key{1, 2, 0x13, 0, 0});
            t.IsTrue(f && f->path == "a/1-2-00000013.png" && f->hasPalette, "the first file is kept");
            t.IsTrue(idx.find(Key{1, 0, 0x13, 4, 4}) != nullptr, "region key");
            t.IsTrue(idx.find(Key{1, 0, 0x13, 0, 0}) != nullptr && idx.find(Key{1, 0, 0x13, 0, 0})->dds, "dds key");
            t.IsTrue(idx.find(Key{9, 0, 0x13, 0, 0}) == nullptr, "missing key");

            // a folder
            namespace fs = std::filesystem;
            const fs::path dir = fs::temp_directory_path() / "ps2x_pack_index_test";
            fs::remove_all(dir);
            fs::create_directories(dir / "deep" / "er");
            auto touch = [&](const fs::path &p, size_t n)
            {
                std::ofstream o(p, std::ios::binary);
                o << std::string(n, 'x');
            };
            touch(dir / "5-6-00000014.png", 10);
            touch(dir / "deep" / "er" / "7-00000000.PNG", 20);
            touch(dir / "deep" / "bad-name.png", 1);
            touch(dir / "deep" / "x.txt", 1);
            PackIndex fi;
            t.IsTrue(scanPack(dir, fi, err), "folder scan");
            t.Equals(fi.entries.size(), size_t(2), "folder entries");
            t.Equals(fi.unparsed, size_t(1), "folder unparsed");
            t.Equals(fi.ignored, size_t(1), "folder ignored");
            const Entry *d = fi.find(Key{7, 0, 0, 0, 0});
            t.IsTrue(d && d->size == 20 && !d->inZip && d->path == "deep/er/7-00000000.PNG", "folder entry");
            fs::remove_all(dir);
            t.IsTrue(!scanPack(dir / "missing", fi, err), "missing path fails");

            // a zip written as Python's zipfile lays it out: local headers, central directory, end record (stored and
            // deflated entries, a directory entry, a comment); only names and sizes are read
            struct ZE { std::string name; uint16_t method; uint32_t csize, usize; };
            auto le16 = [](std::vector<uint8_t> &v, uint32_t x) { v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8)); };
            auto le32 = [&](std::vector<uint8_t> &v, uint32_t x) { le16(v, x & 0xffff); le16(v, x >> 16); };
            auto le64 = [&](std::vector<uint8_t> &v, uint64_t x) { le32(v, uint32_t(x)); le32(v, uint32_t(x >> 32)); };
            auto makeZip = [&](const std::vector<ZE> &list, bool zip64, const std::string &comment)
            {
                std::vector<uint8_t> z;
                std::vector<uint32_t> offs;
                for (const ZE &x : list)
                {
                    offs.push_back(uint32_t(z.size()));
                    le32(z, 0x04034b50);
                    le16(z, 20); le16(z, 0); le16(z, x.method); le16(z, 0); le16(z, 0x21);
                    le32(z, 0); le32(z, x.csize); le32(z, x.usize);
                    le16(z, uint32_t(x.name.size())); le16(z, 0);
                    z.insert(z.end(), x.name.begin(), x.name.end());
                    z.insert(z.end(), x.csize, 0xAB);
                }
                const uint32_t cdStart = uint32_t(z.size());
                for (size_t i = 0; i < list.size(); ++i)
                {
                    const ZE &x = list[i];
                    le32(z, 0x02014b50);
                    le16(z, 20); le16(z, 20); le16(z, 0); le16(z, x.method); le16(z, 0); le16(z, 0x21);
                    le32(z, 0);
                    le32(z, zip64 ? 0xffffffffu : x.csize);
                    le32(z, zip64 ? 0xffffffffu : x.usize);
                    le16(z, uint32_t(x.name.size()));
                    le16(z, zip64 ? 28 : 0); // extra: id 1, 24 bytes of sizes and offset
                    le16(z, 0); le16(z, 0); le16(z, 0); le32(z, 0);
                    le32(z, zip64 ? 0xffffffffu : offs[i]);
                    z.insert(z.end(), x.name.begin(), x.name.end());
                    if (zip64)
                    {
                        le16(z, 1); le16(z, 24);
                        le64(z, x.usize); le64(z, x.csize); le64(z, offs[i]);
                    }
                }
                const uint32_t cdSize = uint32_t(z.size()) - cdStart;
                if (zip64)
                {
                    const uint32_t z64 = uint32_t(z.size());
                    le32(z, 0x06064b50); le64(z, 44); le16(z, 45); le16(z, 45); le32(z, 0); le32(z, 0);
                    le64(z, list.size()); le64(z, list.size()); le64(z, cdSize); le64(z, cdStart);
                    le32(z, 0x07064b50); le32(z, 0); le64(z, z64); le32(z, 1);
                }
                le32(z, 0x06054b50);
                le16(z, 0); le16(z, 0);
                le16(z, zip64 ? 0xffff : uint32_t(list.size())); le16(z, zip64 ? 0xffff : uint32_t(list.size()));
                le32(z, zip64 ? 0xffffffffu : cdSize); le32(z, zip64 ? 0xffffffffu : cdStart);
                le16(z, uint32_t(comment.size()));
                z.insert(z.end(), comment.begin(), comment.end());
                return z;
            };
            const std::vector<ZE> names = {{"pack/", 0, 0, 0},
                                           {"pack/1-2-00000013.png", 0, 5, 5},
                                           {"pack/sub/3-r8x8-00000014.PNG", 8, 7, 90},
                                           {"pack/sub/readme.txt", 8, 3, 9},
                                           {"pack/sub/4-00000000.dds", 0, 4, 4},
                                           {"pack/sub/5-6-00000014-mip1.png", 0, 2, 2}};
            for (int variant = 0; variant < 4; ++variant)
            {
                const std::vector<uint8_t> z = makeZip(names, (variant & 1) != 0, (variant & 2) ? std::string(300, 'c') : std::string());
                const ZipReader rd = [&z](uint64_t o, void *b, size_t n2)
                {
                    if (o > z.size() || n2 > z.size() - o)
                        return false;
                    std::memcpy(b, z.data() + o, n2);
                    return true;
                };
                std::vector<ZipEntryInfo> list;
                t.IsTrue(readZipDirectory(rd, z.size(), list, err), "zip directory reads");
                t.Equals(list.size(), size_t(5), "zip entries, the directory left out");
                t.IsTrue(list[1].name == "pack/sub/3-r8x8-00000014.PNG" && list[1].method == 8 && list[1].size == 90 &&
                             list[1].compressedSize == 7 && list[1].localHeaderOffset > 0,
                         "zip entry fields");
                PackIndex zi;
                for (const ZipEntryInfo &x : list)
                {
                    Entry info;
                    info.inZip = true;
                    info.size = x.size;
                    info.method = x.method;
                    info.localHeaderOffset = x.localHeaderOffset;
                    zi.addFile(x.name, info);
                }
                t.Equals(zi.entries.size(), size_t(3), "zip index entries");
                t.Equals(zi.unparsed, size_t(1), "zip unparsed");
                t.Equals(zi.ignored, size_t(1), "zip ignored");
                const Entry *r = zi.find(Key{3, 0, 0x14, 8, 8});
                t.IsTrue(r && r->inZip && r->method == 8 && r->size == 90, "zip region entry");
            }
            // damaged zips fail without crashing
            {
                std::vector<uint8_t> z = makeZip(names, false, "");
                std::vector<ZipEntryInfo> list;
                const ZipReader rd = [&z](uint64_t o, void *b, size_t n2)
                {
                    if (o > z.size() || n2 > z.size() - o)
                        return false;
                    std::memcpy(b, z.data() + o, n2);
                    return true;
                };
                t.IsTrue(!readZipDirectory(rd, 10, list, err), "too small");
                std::vector<uint8_t> junk(500, 0x41);
                z = junk;
                t.IsTrue(!readZipDirectory(rd, z.size(), list, err), "no end record");
                z = makeZip(names, false, "");
                z[z.size() - 22 + 16] = 0xff; // central directory offset out of range
                z[z.size() - 22 + 17] = 0xff;
                t.IsTrue(!readZipDirectory(rd, z.size(), list, err), "directory out of range");
            }
        });

        // MKSM: texture replacements (patch 0087): which cached images take a replacement, and their pack key.
        tc.Run("a cached texture image takes a replacement only when it is the whole long-term texture", [](TestCase &t)
        {
            using namespace GSTextureHash;
            using GSTextureReplace::Created;
            using GSTextureReplace::Skip;
            const uint64_t tex0 = (uint64_t(PSM_T8) << 20) | (uint64_t(2) << 14) | 1000 | (uint64_t(7) << 26) |
                                  (uint64_t(6) << 30) | (uint64_t(3000) << 37);
            Created c;
            // paraLLEl-GS's descriptor has no CBP, CSM or CLD: the palette comes from the TEX0 of the last CLUT load
            c.regs[0] = tex0 & ~(uint64_t(0x3FFF) << 37);
            c.regs[6] = tex0 | (uint64_t(1) << 61);
            c.rect[2] = 128;
            c.rect[3] = 64;
            c.rect[4] = 1;
            c.longTerm = true;
            t.IsTrue(GSTextureReplace::eligibility(c) == Skip::None, "a whole T8 texture");
            Created s = c;
            s.longTerm = false;
            t.IsTrue(GSTextureReplace::eligibility(s) == Skip::ShortTerm, "short-term (feedback) images are left alone");
            s = c;
            s.samples = 4;
            t.IsTrue(GSTextureReplace::eligibility(s) == Skip::SuperSampled, "super-sampled");
            s = c;
            s.rect[4] = 3;
            t.IsTrue(GSTextureReplace::eligibility(s) == Skip::None, "mipmapped, named by its level 0");
            s = c;
            s.rect[0] = 16;
            s.rect[2] = 64;
            t.IsTrue(GSTextureReplace::eligibility(s) == Skip::None, "an image of part of the texture, inside it");
            s.rect[0] = 80;
            t.IsTrue(GSTextureReplace::eligibility(s) == Skip::Part, "a part reaching past the texture");
            s = c;
            s.regs[3] = 3u << 2; // WMT REGION_REPEAT
            t.IsTrue(GSTextureReplace::eligibility(s) == Skip::RegionRepeat, "region repeat");
            s = c;
            s.regs[3] = 2u; // WMS REGION_CLAMP: clamped when sampled, the image is whole
            t.IsTrue(GSTextureReplace::eligibility(s) == Skip::None, "region clamp is fine");
            s = c;
            s.regs[0] = (tex0 & ~(uint64_t(63) << 20)) | (uint64_t(0x31) << 20); // PSMZ24
            t.IsTrue(GSTextureReplace::eligibility(s) == Skip::Format, "a depth buffer read as a texture");

            // the key is the name PCSX2 gives: texture hash, palette hash (from the CBP of the CLUT load), bits
            std::vector<uint8_t> vram(kVramSize);
            for (size_t i = 0; i < vram.size(); ++i)
                vram[i] = uint8_t((i * 2654435761u) >> 13);
            GSTexturePack::Key key;
            t.IsTrue(GSTextureReplace::keyOf(vram.data(), c, key), "a T8 texture with a CT32 palette is named");
            const Tex0 t8 = Tex0::decode(tex0);
            std::vector<uint32_t> entries;
            t.IsTrue(palette(vram.data(), t8, t8, entries), "the palette at its CBP");
            t.Equals(key.texHash, textureHash(vram.data(), t8), "texture hash");
            t.Equals(key.clutHash, paletteHash(entries), "palette hash");
            t.Equals(key.bits, bits(t8), "bits");
            t.Equals(key.regionWidth, 0u, "no region");
            GSTexturePack::PackIndex index;
            const std::string name = GSTextureHash::name(key.texHash, key.clutHash, key.bits, true) + ".png";
            t.IsTrue(index.addFile("sub/" + name, GSTexturePack::Entry()), "the name parses");
            t.IsTrue(index.find(key) != nullptr, "and the pack finds the texture by its key");

            // block tags: the same uploads give the same key, another texture or palette upload another
            GSTextureReplace::BlockTags tags;
            uint32_t blocks = 0, whole = 0;
            GSTextureReplace::BlockTags::forEachBlock(1000, 2, PSM_T8, 0, 0, 128, 64, [&](uint32_t, bool w) {
                ++blocks;
                whole += w ? 1u : 0u;
            });
            t.Equals(blocks, 32u, "a 128x64 T8 texture is one page, 32 blocks");
            t.Equals(whole, 32u, "all of them whole");
            blocks = 0;
            GSTextureReplace::BlockTags::forEachBlock(3000, 1, PSM_CT32, 0, 0, 8, 2, [&](uint32_t b, bool w) {
                ++blocks;
                t.IsTrue(b == 3000u && !w, "a 16-colour palette is part of its first block");
            });
            t.Equals(blocks, 1u, "one block");
            uint64_t k1 = 0, k2 = 0, k3 = 0, k4 = 0;
            tags.upload(1000, 2, PSM_T8, 0, 0, 128, 64, 0x1111);
            tags.upload(3000, 1, PSM_CT32, 0, 0, 16, 16, 0x2222);
            t.IsTrue(tags.key(c, k1), "a keyed texture");
            tags.upload(1000, 2, PSM_T8, 0, 0, 128, 64, 0x1111);
            tags.upload(3000, 1, PSM_CT32, 0, 0, 16, 16, 0x2222);
            t.IsTrue(tags.key(c, k2) && k1 == k2, "uploaded again, the same key");
            tags.upload(1000, 2, PSM_T8, 0, 0, 128, 64, 0x3333);
            t.IsTrue(tags.key(c, k3) && k3 != k1, "another texture, another key");
            tags.upload(1000, 2, PSM_T8, 0, 0, 128, 64, 0x1111);
            tags.upload(3000, 1, PSM_CT32, 0, 0, 16, 16, 0x4444);
            t.IsTrue(tags.key(c, k4) && k4 != k1, "another palette, another key");
            tags.upload(3000, 1, PSM_CT32, 0, 0, 16, 16, 0x2222);
            tags.unknown(1000, 2, PSM_T8, 32, 0, 16, 16);
            t.IsTrue(tags.key(c, k4) && k4 != k1, "a local copy into the texture, another key");
            uint64_t k5 = 0, k6 = 0;
            tags.upload(1000, 2, PSM_T8, 0, 0, 128, 64, 0x1111);
            t.IsTrue(tags.key(c, k5) && k5 == k1, "uploaded whole again, the first key");
            tags.forget();
            t.IsTrue(tags.key(c, k6) && k6 != k1, "forgotten (replacements switched off and on), another key");
        });

        // MKSM: patch 0090: the cache of a pack (its pictures ready for the GPU), written and read back
        tc.Run("a pack's cache holds its pictures' levels, and is used only for the pack it was made from", [](TestCase &t)
        {
            namespace fs = std::filesystem;
            using namespace GSTextureCache;
            const fs::path dir = fs::temp_directory_path() / "ps2x_hd_cache_test";
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir / "replacements", ec);
            {
                std::ofstream(dir / "replacements" / "0123456789abcdef-00000102.png", std::ios::binary) << "x";
                std::ofstream(dir / "replacements" / "fedcba9876543210-0011223344556677-00000293.png", std::ios::binary) << "yy";
            }
            GSTexturePack::PackIndex index;
            t.IsTrue(GSTexturePack::scanFolder(dir / "replacements", index) && index.entries.size() == 2, "the pack");
            t.Equals(pathFor(dir / "replacements").filename().string(), std::string("replacements.cache"), "beside the folder");
            t.Equals(levelCount(256, 64), 9u, "a full chain");
            t.Equals(unsigned(imageBytes(BC7, 6, 6, levelCount(6, 6))), unsigned(4 * 16 + 16 + 16), "BC7: 4x4 blocks, padded");
            const uint64_t print = fingerprint(index);
            Writer w;
            std::string error;
            t.IsTrue(w.begin(pathFor(dir / "replacements"), print, error), "begun");
            const GSTexturePack::Key a = index.entries.begin()->first, b = std::next(index.entries.begin())->first;
            std::vector<uint8_t> bc7(size_t(imageBytes(BC7, 8, 4, levelCount(8, 4))), 0x11);
            std::vector<uint8_t> rgba(size_t(imageBytes(RGBA8, 2, 2, 2)), 0x22);
            rgba[0] = 0x33;
            t.IsTrue(w.add(a, BC7, 8, 4, levelCount(8, 4), bc7), "a BC7 picture");
            t.IsTrue(w.add(b, RGBA8, 2, 2, 2, rgba), "an RGBA picture");
            t.IsTrue(!w.add(b, RGBA8, 2, 2, 2, bc7), "the data of another size refused");
            t.IsTrue(w.finish(error), "finished");
            Reader r;
            t.IsTrue(r.open(pathFor(dir / "replacements"), print, error) && r.count() == 2, "read back");
            const FileEntry *e = r.find(b);
            std::vector<uint8_t> data;
            t.IsTrue(e && e->format == RGBA8 && e->width == 2 && e->levels == 2 && r.read(*e, data) && data == rgba,
                     "its data as written");
            e = r.find(a);
            t.IsTrue(e && e->format == BC7 && r.read(*e, data) && data == bc7, "the other's");
            {
                // MKSM: patch 0095: the file in memory, the pictures copied from it
                std::ifstream whole(pathFor(dir / "replacements"), std::ios::binary);
                const std::vector<uint8_t> memory((std::istreambuf_iterator<char>(whole)), std::istreambuf_iterator<char>());
                std::vector<uint8_t> copy = memory;
                r.useMemory(copy.data(), copy.size());
                copy[size_t(e->offset)] = 0x5a; // read from memory, not from the file
                std::vector<uint8_t> fromMemory;
                t.IsTrue(r.read(*e, fromMemory) && fromMemory.size() == bc7.size() && fromMemory[0] == 0x5a &&
                             std::equal(fromMemory.begin() + 1, fromMemory.end(), bc7.begin() + 1),
                         "a picture copied from the cache in memory");
                r.useMemory(copy.data(), e->offset); // memory shorter than the picture: from the file
                t.IsTrue(r.read(*e, fromMemory) && fromMemory == bc7, "past the memory given: read from the file");
                r.useMemory(nullptr, 0);
            }
            Reader stale;
            t.IsTrue(!stale.open(pathFor(dir / "replacements"), print + 1, error), "another state of the pack: not used");
            fs::last_write_time(dir / "replacements" / "0123456789abcdef-00000102.png",
                                fs::last_write_time(dir / "replacements" / "0123456789abcdef-00000102.png") + std::chrono::hours(1), ec);
            GSTexturePack::PackIndex changed;
            GSTexturePack::scanFolder(dir / "replacements", changed);
            t.IsTrue(fingerprint(changed) != print, "a picture written again changes the fingerprint");
            fs::remove_all(dir, ec);
        });

        // MKSM: patch 0091: the pictures used in each scene, learned and read back to load them ahead
        tc.Run("the pictures a scene used are learned once and read back for the pack as it is", [](TestCase &t)
        {
            using namespace GSTextureCache;
            GSTexturePack::PackIndex index;
            GSTexturePack::Entry info;
            t.IsTrue(index.addFile("0123456789abcdef-00000102.png", info), "a picture");
            t.IsTrue(index.addFile("fedcba9876543210-0011223344556677-00000293.png", info), "another");
            const GSTexturePack::Key a = index.entries.begin()->first, b = std::next(index.entries.begin())->first;
            t.Equals(Scenes::pathFor("Packs/replacements/").filename().string(), std::string("replacements.scenes"), "beside the pack");
            Scenes learned;
            std::ostringstream file;
            t.IsTrue(learned.learn(0x65, a, &file) && learned.learn(0x65, b, &file) && learned.learn(3, a, &file), "learned");
            t.IsTrue(!learned.learn(0x65, a, &file), "once per scene");
            GSTexturePack::Key gone = a;
            gone.texHash ^= 1;
            learned.learn(3, gone, &file); // a picture the pack no longer has
            Scenes read;
            std::istringstream in(file.str() + "not a line\n");
            t.Equals(unsigned(read.read(in, index)), 3u, "read back, the picture not in the pack left out");
            t.IsTrue(read.find(0x65) && read.find(0x65)->size() == 2 && read.find(3)->count(a) && !read.find(7), "by scene");
        });

        // MKSM: patch 0093: the replacement pictures released from GPU memory
        tc.Run("the pictures idle longest are released over the budget, the scene's last, recent ones never", [](TestCase &t)
        {
            using namespace GSTextureResidency;
            const uint64_t MB = uint64_t(1) << 20;
            Policy policy;
            policy.budget = 100 * MB;
            policy.target = 80 * MB;
            policy.minIdle = 5000;
            policy.maxIdle = 300000;
            const uint64_t now = 1000000;
            std::vector<Picture> under = {{0, 40 * MB, now - 60000, false}, {1, 40 * MB, now - 1000, false}};
            t.IsTrue(chooseReleases(under, now, policy).empty(), "under the budget, nothing idle for long: kept");
            std::vector<Picture> over = {{0, 30 * MB, now - 20000, true},  // in the scene, idle longest
                                         {1, 30 * MB, now - 10000, false},
                                         {2, 30 * MB, now - 15000, false},
                                         {3, 30 * MB, now - 100, false}}; // drawn just now
            std::vector<size_t> out = chooseReleases(over, now, policy);
            t.Equals(out.size(), size_t(2), "120 MB down to 80: two of 30 MB");
            t.IsTrue(out.size() == 2 && out[0] == 2 && out[1] == 1, "outside the scene first, the longest idle first");
            over[2].lastUsed = over[1].lastUsed = now - 1000;
            out = chooseReleases(over, now, policy);
            t.IsTrue(out.size() == 1 && out[0] == 0, "then the scene's, never one drawn in the last seconds");
            std::vector<Picture> old = {{0, 1 * MB, now - 400000, false}, {1, 1 * MB, now - 400000, true}};
            out = chooseReleases(old, now, policy);
            t.IsTrue(out.size() == 1 && out[0] == 0, "idle for minutes outside the scene: released under the budget too");
            policy.maxIdle = 0;
            t.IsTrue(chooseReleases(old, now, policy).empty(), "maxIdle 0: only over the budget");
            std::vector<Picture> huge = {{0, uint64_t(64) << 30, now - 60000, false}};
            t.IsTrue(chooseReleases(huge, now, Policy{}).empty(), "no budget by default: only idleness releases");
        });

        // MKSM: patch 0089: the states of the blocks (where a texture is named from) and the copy of GS memory
        tc.Run("textures are named from a copy of GS memory written from the uploads, never from drawn buffers", [](TestCase &t)
        {
            using namespace GSTextureHash;
            using GSTextureReplace::BlockTags;
            using GSTextureReplace::Created;
            const uint64_t tex0 = (uint64_t(PSM_T8) << 20) | (uint64_t(2) << 14) | 1000 | (uint64_t(7) << 26) |
                                  (uint64_t(6) << 30) | (uint64_t(3000) << 37);
            Created c;
            c.regs[0] = tex0 & ~(uint64_t(0x3FFF) << 37);
            c.regs[6] = tex0 | (uint64_t(1) << 61);
            BlockTags tags;
            t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Valid), "GS memory starts cleared, as the copy");
            tags.unknown(1000, 2, PSM_T8, 32, 0, 16, 16);
            t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Unknown), "a local copy into the texture: unknown");
            tags.upload(1000, 2, PSM_T8, 0, 0, 128, 64, 0x1111);
            t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Valid), "uploaded whole: known again");
            tags.unknown(3000, 1, PSM_CT32, 0, 0, 16, 16);
            t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Unknown), "the palette's page counts too");
            tags.upload(3000, 1, PSM_CT32, 0, 0, 16, 16, 0x2222);
            uint64_t k1 = 0, k2 = 0;
            t.IsTrue(tags.key(c, k1), "keyed");
            tags.drawn(992, 2, PSM_CT32, 0, 0, 128, 64, false, 5); // a buffer over the texture's page
            t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Drawn), "drawn into by the GPU");
            t.IsTrue(tags.key(c, k2) && k2 != k1, "drawn, another key (a name found before does not hold)");
            tags.upload(1000, 2, PSM_T8, 0, 0, 128, 64, 0x1111);
            t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Valid), "its blocks uploaded whole again: known (by block, not page)");
            tags.drawn(992, 2, PSM_CT32, 0, 32, 128, 32, false, 6); // the buffer's second row of pages only (its scissor)
            t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Valid), "drawn below the texture (scissor): still known");
            tags.drawn(2976, 1, PSM_CT32, 0, 0, 64, 32, false, 7); // the palette's page (blocks 2976-3007)
            t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Drawn), "the palette drawn over: drawn");
            tags.upload(3000, 1, PSM_CT32, 0, 0, 16, 16, 0x2222);
            tags.upload(1000, 2, PSM_T8, 0, 0, 128, 64, 0x1111);
            // a depth buffer's corner (as the backend gives it: the colour format of its size, whole pages)
            tags.drawn(992, 2, PSM_CT32, 0, 0, 16, 8, true, 8);
            t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Drawn), "a depth buffer marks whole pages");
            t.Equals(tags.drawnEvent(c), 8u, "the drawing that marked it");
            {
                // a 16-colour palette uploaded into a block drawn into before: 64 bytes of it, known from the upload
                const uint64_t tex4 = (uint64_t(PSM_T4) << 20) | (uint64_t(2) << 14) | 4000 | (uint64_t(7) << 26) |
                                      (uint64_t(7) << 30) | (uint64_t(3000) << 37);
                Created c4;
                c4.regs[0] = tex4 & ~(uint64_t(0x3FFF) << 37);
                c4.regs[6] = tex4 | (uint64_t(1) << 61);
                tags.upload(4000, 2, PSM_T4, 0, 0, 128, 128, 0x4444);
                tags.drawn(2976, 1, PSM_CT32, 0, 0, 64, 32, false, 9);
                t.Equals(unsigned(tags.state(c4)), unsigned(BlockTags::Drawn), "its palette's block drawn over: drawn");
                GSTextureReplace::Shadow copy;
                const std::vector<uint8_t> colours(64, 0x5a);
                t.IsTrue(copy.write((uint64_t(PSM_CT32) << 56) | (uint64_t(1) << 48) | (uint64_t(3000) << 32), 0,
                                    (uint64_t(2) << 32) | 8u, colours.data(), colours.size(), &tags),
                         "the palette written into the copy");
                tags.upload(3000, 1, PSM_CT32, 0, 0, 8, 2, 0x5555);
                t.Equals(unsigned(tags.state(c4)), unsigned(BlockTags::Valid),
                         "the 16 colours uploaded since: known, though the rest of the block is not");
                t.Equals(unsigned(tags.state(c)), unsigned(BlockTags::Drawn), "a 256-colour palette there: still drawn");
            }

            // the copy holds what the GS holds: texels read back at the addresses the hashes read
            GSTextureReplace::Shadow shadow;
            auto upload = [](uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
                return std::array<uint64_t, 3>{(uint64_t(psm) << 56) | (uint64_t(bw) << 48) | (uint64_t(bp) << 32),
                                               (uint64_t(y) << 48) | (uint64_t(x) << 32),
                                               (uint64_t(h) << 32) | w};
            };
            auto pattern = [](size_t n) {
                std::vector<uint8_t> d(n);
                for (size_t i = 0; i < n; ++i)
                    d[i] = uint8_t((i * 2654435761u) >> 11);
                return d;
            };
            {
                const auto r = upload(PSM_T8, 1000, 2, 0, 0, 128, 64);
                const auto d = pattern(128 * 64);
                t.IsTrue(shadow.write(r[0], r[1], r[2], d.data(), d.size()), "T8 written");
                Layout l{};
                layoutOf(PSM_T8, l);
                Tex0 tt = Tex0::decode(tex0);
                bool same = true;
                for (uint32_t y = 0; y < 64; ++y)
                    for (uint32_t x = 0; x < 128; ++x)
                        same = same && readIndex(shadow.vram.data(), l, tt, x, y) == d[y * 128 + x];
                t.IsTrue(same, "T8: every index where the GS puts it");
            }
            {
                const uint64_t t4 = (uint64_t(PSM_T4) << 20) | (uint64_t(2) << 14) | 2000 | (uint64_t(7) << 26) | (uint64_t(6) << 30);
                const auto r = upload(PSM_T4, 2000, 2, 0, 0, 128, 64);
                const auto d = pattern(128 * 64 / 2);
                t.IsTrue(shadow.write(r[0], r[1], r[2], d.data(), d.size()), "T4 written");
                Layout l{};
                layoutOf(PSM_T4, l);
                const Tex0 tt = Tex0::decode(t4);
                bool same = true;
                for (uint32_t y = 0; y < 64; ++y)
                    for (uint32_t x = 0; x < 128; ++x)
                    {
                        const size_t i = size_t(y) * 128 + x;
                        const uint8_t want = (i & 1) ? uint8_t(d[i / 2] >> 4) : uint8_t(d[i / 2] & 15);
                        same = same && readIndex(shadow.vram.data(), l, tt, x, y) == want;
                    }
                t.IsTrue(same, "T4: every nibble where the GS puts it");
            }
            for (const uint32_t psm : {PSM_CT32, PSM_CT16})
            {
                const uint64_t ct = (uint64_t(psm) << 20) | (uint64_t(1) << 14) | 3200 | (uint64_t(4) << 26) | (uint64_t(4) << 30);
                const auto r = upload(psm, 3200, 1, 0, 0, 16, 16);
                const size_t bytes = psm == PSM_CT32 ? 4 : 2;
                const auto d = pattern(16 * 16 * bytes);
                t.IsTrue(shadow.write(r[0], r[1], r[2], d.data(), d.size()), "written");
                Layout l{};
                layoutOf(psm, l);
                const Tex0 tt = Tex0::decode(ct);
                bool same = true;
                for (uint32_t y = 0; y < 16; ++y)
                    for (uint32_t x = 0; x < 16; ++x)
                    {
                        const uint32_t at = psm == PSM_CT32 ? addressCT32(l, tt.tbp0, tt.tbw, x, y) : addressCT16(l, tt.tbp0, tt.tbw, x, y);
                        for (size_t k = 0; k < bytes; ++k)
                            same = same && shadow.vram[at + k] == d[(y * 16 + x) * bytes + k];
                    }
                t.IsTrue(same, psm == PSM_CT32 ? "CT32: every texel where the GS puts it" : "CT16: every texel where the GS puts it");
            }
            const auto z = upload(0x30, 4000, 1, 0, 0, 8, 8);
            std::vector<uint8_t> d(8 * 8 * 4);
            t.IsTrue(!shadow.write(z[0], z[1], z[2], d.data(), d.size()), "a depth format is not written (named from the GPU)");
        });

        tc.Run("a 2x field keeps its own rows and the fields are woven as at 1x", [](TestCase &t)
        {
            const auto field = [](std::initializer_list<uint8_t> rows)
            {
                std::vector<uint8_t> pixels;
                for (uint8_t value : rows)
                    pixels.insert(pixels.end(), 8u, value); // two RGBA pixels per row
                return pixels;
            };
            // a 2x5 field: its own rows 0, 2, 4, the other field's lines between them
            const std::vector<uint8_t> top2x = field({0x10u, 0x99u, 0x30u, 0x99u, 0x50u});
            const std::vector<uint8_t> bottom2x = field({0x20u, 0x99u, 0x40u, 0x99u, 0x60u});
            std::vector<uint8_t> top, bottom;
            uint32_t height = 5u;
            GsFieldBlend::takeOwnRows(top, top2x.data(), 2u, height);
            t.Equals(height, 3u, "rows 0, 2 and 4 are kept");
            t.Equals(static_cast<uint32_t>(top[8u]), 0x30u, "the second row kept is row 2");
            t.Equals(top.size(), static_cast<size_t>(2u * 3u * 4u), "two pixels a row, three rows");
            height = 5u;
            GsFieldBlend::takeOwnRows(bottom, bottom2x.data(), 2u, height);

            GsFieldBlend blend;
            height = 3u;
            blend.apply(top, 2u, height, 0u, 512u);
            height = 3u;
            blend.apply(bottom, 2u, height, 80u, 512u);
            t.Equals(height, 6u, "the woven picture is twice the kept rows");
            for (uint32_t row = 1u; row < 5u; ++row) // the inner rows (the edges are blended with themselves)
                t.Equals(static_cast<uint32_t>(bottom[row * 8u]), 0x10u * (row + 1u), "the rows of both fields interleave in order");
        });

        tc.Run("field rendering is woven into the full-height picture", [](TestCase &t)
        {
            t.IsTrue(GsFieldBlend::applies(3u), "interlaced frame mode (SMODE2 INT and FFMD) should rebuild the picture");
            t.IsTrue(!GsFieldBlend::applies(1u), "interlaced field mode shows each frame as it is");
            t.IsTrue(!GsFieldBlend::applies(0u), "progressive output shows each frame as it is");

            const auto field = [](std::initializer_list<uint8_t> rows)
            {
                std::vector<uint8_t> pixels;
                for (const uint8_t value : rows)
                    pixels.insert(pixels.end(), 4u, value); // one RGBA pixel per row
                return pixels;
            };
            const auto rowValue = [](const std::vector<uint8_t> &pixels, uint32_t row)
            { return static_cast<uint32_t>(pixels[row * 4u]); };

            GsFieldBlend blend;
            std::vector<uint8_t> first = field({0x10u, 0x10u, 0x10u});
            uint32_t height = 3u;
            blend.apply(first, 1u, height, 0u, 512u);
            t.Equals(height, 6u, "the picture should be twice the field's height");
            t.Equals(rowValue(first, 3u), 0x10u, "a lone field should be shown with each row twice");

            // The game's fields: the second one's rows fall between the first one's (a ramp 0x10, 0x20, ... 0x60).
            std::vector<uint8_t> top = field({0x10u, 0x30u, 0x50u});
            std::vector<uint8_t> again = top;
            std::vector<uint8_t> bottom = field({0x20u, 0x40u, 0x60u});
            GsFieldBlend ramp;
            height = 3u;
            ramp.apply(top, 1u, height, 0u, 512u);
            height = 3u;
            ramp.apply(again, 1u, height, 0u, 512u);
            t.Equals(rowValue(again, 0u), 0x10u, "the same buffer shown again should not be woven with itself");
            height = 3u;
            ramp.apply(bottom, 1u, height, 80u, 512u);
            t.IsTrue(!ramp.currentOnTop, "the field whose rows fall between the other's should go on the odd rows");
            t.Equals(rowValue(bottom, 1u), 0x20u, "row 1 should be the second field's first row");
            t.Equals(rowValue(bottom, 2u), 0x30u, "row 2 should be the first field's second row");
            t.Equals(rowValue(bottom, 3u), 0x40u, "row 3 should be the second field's second row");
            t.Equals(rowValue(bottom, 4u), 0x50u, "row 4 should be the first field's third row");

            // A buffer held on screen stops being woven with the picture before it.
            for (uint32_t latch = 0u; latch <= GsFieldBlend::kHeldLatches; ++latch)
            {
                std::vector<uint8_t> held = field({0x20u, 0x40u, 0x60u});
                height = 3u;
                ramp.apply(held, 1u, height, 80u, 512u);
                if (latch == GsFieldBlend::kHeldLatches)
                    t.Equals(rowValue(held, 0u), 0x20u, "a held field should be shown on its own, each row twice");
            }

            GsFieldBlend tall;
            std::vector<uint8_t> a = field({0x10u, 0x10u});
            std::vector<uint8_t> b = field({0x31u, 0x31u});
            height = 2u;
            tall.apply(a, 1u, height, 0u, 3u);
            height = 2u;
            tall.apply(b, 1u, height, 80u, 3u);
            t.Equals(height, 2u, "a picture taller than the host texture should stay at field height");
            t.Equals(rowValue(b, 0u), 0x21u, "and be the mean of the two fields, rounded up");
        });

        // MKSM: the window shows a PS2 frame at its display aspect, as large as it fits and centred; 0 fills the window.
        // The picture was scaled with square pixels, so a 640x448 frame came out 1.43:1 instead of a TV's 4:3.
        tc.Run("the host picture keeps its display aspect in any window", [](TestCase &t)
        {
            const auto approx = [](float a, float b) { return a - b < 0.01f && b - a < 0.01f; };
            const Ps2HostPictureRect wide = ps2HostPictureRect(1920.0f, 1080.0f, 4.0f / 3.0f);
            t.IsTrue(approx(wide.width, 1440.0f) && approx(wide.height, 1080.0f), "a 4:3 picture in a 16:9 window is pillarboxed");
            t.IsTrue(approx(wide.x, 240.0f) && approx(wide.y, 0.0f), "the pillarboxed picture is centred");
            const Ps2HostPictureRect tall = ps2HostPictureRect(640.0f, 960.0f, 16.0f / 9.0f);
            t.IsTrue(approx(tall.width, 640.0f) && approx(tall.height, 360.0f), "a 16:9 picture in a tall window is letterboxed");
            t.IsTrue(approx(tall.x, 0.0f) && approx(tall.y, 300.0f), "the letterboxed picture is centred");
            const Ps2HostPictureRect fill = ps2HostPictureRect(1000.0f, 500.0f, 0.0f);
            t.IsTrue(approx(fill.width, 1000.0f) && approx(fill.height, 500.0f) && approx(fill.x, 0.0f) && approx(fill.y, 0.0f),
                     "aspect 0 fills the window");
        });

        // MKSM: a game override draws over the picture through ps2SetHostOverlay; the window loop calls it with the
        // window's size and the picture's rectangle.
        tc.Run("the host overlay is called with the window and the picture, and can be removed", [](TestCase &t)
        {
            static int calls = 0;
            static float seenWidth = 0.0f, seenPictureX = 0.0f;
            calls = 0;
            ps2DrawHostOverlay(800.0f, 600.0f, Ps2HostPictureRect{});
            t.Equals(calls, 0, "no overlay: nothing is called");
            ps2SetHostOverlay([](float windowWidth, float, const Ps2HostPictureRect &picture)
                              {
                                  ++calls;
                                  seenWidth = windowWidth;
                                  seenPictureX = picture.x;
                              });
            ps2DrawHostOverlay(1920.0f, 1080.0f, ps2HostPictureRect(1920.0f, 1080.0f, 4.0f / 3.0f));
            t.Equals(calls, 1, "the overlay is called once a frame");
            t.IsTrue(seenWidth == 1920.0f && seenPictureX == 240.0f, "it gets the window's width and the picture's rectangle");
            ps2SetHostOverlay(nullptr);
            ps2DrawHostOverlay(1920.0f, 1080.0f, Ps2HostPictureRect{});
            t.Equals(calls, 1, "a removed overlay is not called");
        });

        // MKSM: the window is paced by raylib's timer unless a game override paces it to the game's vertical blank.
        tc.Run("the window keeps its own pacing unless an override paces it to the game", [](TestCase &t)
        {
            t.IsFalse(ps2HostPaceToGame().load(), "the timer by default");
            t.Equals(ps2HostFrameCap().load(), 60, "raylib's 60 Hz cap by default");
            t.IsFalse(ps2HostVsync().load(), "no vertical sync by default");
            t.IsTrue(kPs2HostPaceTimeout > 0.0 && kPs2HostPaceTimeout < 0.1, "a stalled game never freezes the window for long");
        });

        // MKSM: upstream's GPU backend (paraLLEl-GS, feature/performance-patch-1) takes the GS commands raw: the frontend
        // hands it every GIF packet with its PATH and every register write, decodes nothing itself, and leaves SIGNAL,
        // FINISH and LABEL to it. Its pictures come deinterlaced: the frontend's field weave leaves them alone.
        tc.Run("a raw-command GS backend gets the GIF packets with their PATH and its pictures are not woven again", [](TestCase &t)
        {
            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            GSRegisters priv{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &priv);
            auto backend = std::make_unique<RawCommandBackend>();
            RawCommandBackend &raw = *backend;
            gs.setRasterBackend(std::move(backend));

            const uint64_t packed[] = {1ull | (1ull << 15) | (1ull << 60), 14ull, 0xff112233ull, GS_REG_RGBAQ};
            const auto *packet = reinterpret_cast<const uint8_t *>(packed);
            GifArbiter arbiter([&](GifPathId path, const uint8_t *data, uint32_t size)
                               { gs.processGIFPacket(data, size, static_cast<uint32_t>(path)); });
            for (const GifPathId path : {GifPathId::Path3, GifPathId::Path1, GifPathId::Path2})
                arbiter.submit(path, packet, sizeof(packed));
            arbiter.drain();
            arbiter.drain();
            t.Equals(raw.packets.size(), static_cast<size_t>(3u), "the arbiter should hand over each packet once");
            bool pathsKept = raw.packets.size() == 3u;
            for (size_t i = 0; pathsKept && i < raw.packets.size(); ++i)
                pathsKept = static_cast<uint32_t>(raw.packets[i].pathId) == i + 1u && // drained by priority: PATH1, 2, 3
                            raw.packets[i].data == std::vector<uint8_t>(packet, packet + sizeof(packed));
            t.IsTrue(pathsKept, "each packet should keep its PATH and its bytes");
            t.IsTrue(gs.processNativePackedGIFPacket(packet, sizeof(packed)), "a native packed packet should be taken");
            t.IsTrue(raw.packets.size() == 4u && raw.packets.back().pathId == GifPathId::Path3, "and go to PATH3");
            t.IsTrue(raw.registers.empty(), "the frontend should not decode the GIF data itself");
            gs.processGIFPacket(packet, 16u, 1u);
            gs.processGIFPacket(packet + 16, 16u, 1u);
            t.IsTrue(raw.packets.size() == 6u && raw.packets[4].data.size() == 16u, "a packet split in two should arrive in two parts");

            const uint8_t imageBytes[] = {1, 2, 3, 4, 5};
            gs.uploadImageNative(1u, 2u, 3u, 0u, imageBytes, sizeof(imageBytes));
            t.IsTrue(raw.registers == std::vector<std::pair<uint8_t, uint64_t>>{
                                          {GS_REG_BITBLTBUF, 1u}, {GS_REG_TRXPOS, 2u}, {GS_REG_TRXREG, 3u}, {GS_REG_TRXDIR, 0u}},
                     "a native upload should set up the transfer through the backend's registers");
            t.IsTrue(raw.image == std::vector<uint8_t>(imageBytes, imageBytes + sizeof(imageBytes)), "and hand it the bytes");
            raw.registers.clear();

            gs.writeRegister(GS_REG_SIGNAL, ~0ull);
            gs.writeRegister(GS_REG_FINISH, 0ull);
            gs.writeRegister(GS_REG_LABEL, ~0ull);
            t.IsTrue(priv.csr.load() == 0u && priv.siglblid == 0u, "SIGNAL, FINISH and LABEL belong to the backend");
            gs.writeRegister(GS_REG_TEX0_1, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            t.IsTrue(raw.batches == 0u && raw.cluts == 0u && raw.transfers == 0u, "no CPU drawing should happen");
            t.Equals(raw.registers.size(), static_cast<size_t>(5u), "the register writes should go to the backend");
            t.Equals(gs.getDebugSnapshot().ctx[0].frame.fbp, 37u, "the debug state should come from the backend");
            t.Equals(gs.getContextFrame(0).fbp, 37u, "and so should the context frame");

            priv.pmode = 1u;
            priv.smode2 = 3u; // interlaced frame mode: the frontend's weave would rebuild the picture
            priv.dispfb1 = 0u;
            priv.csr.store(0x2000u); // CSR.FIELD
            gs.vblank();
            t.IsTrue(raw.vblanks == 1u && raw.vblankField == 1u && raw.vblankDeinterlace,
                     "a vertical blank should reach the backend with the field and the weave setting");
            gs.setFieldBlending(false);
            gs.vblank();
            t.IsTrue(raw.vblanks == 2u && !raw.vblankDeinterlace, "PS2X_DEINTERLACE=0 should reach the backend too");
            gs.setFieldBlending(true);

            gs.latchHostPresentationFrame();
            std::vector<uint8_t> pixels;
            uint32_t width = 0u, height = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(pixels, width, height), "the backend's picture should be latched");
            t.IsTrue(width == 640u && height == 256u, "a deinterlaced picture keeps its size (the weave would double it)");
            t.IsTrue(!pixels.empty() && pixels[0] == 0x80u, "and its pixels");
        });

        // MKSM: a field the GPU backend scanned out at its vertical blank is woven with the field just before it, even
        // when the host's refresh (not locked to the game's fields) skipped that one, and the order follows the field's
        // parity, learned from the combing and kept against single contrary pairs: the picture shook from time to time
        // when the weave paired fields two apart or swapped the order of moving pictures.
        tc.Run("a scanned field is woven with its neighbour, in the order of its parity", [](TestCase &t)
        {
            const auto field = [](std::initializer_list<uint8_t> rows)
            {
                std::vector<uint8_t> pixels;
                for (const uint8_t value : rows)
                    pixels.insert(pixels.end(), 4u, value); // one RGBA pixel per row
                return pixels;
            };

            GsFieldBlend blend;
            uint32_t height = 3u;
            std::vector<uint8_t> first = field({0x10u, 0x30u, 0x50u});
            blend.apply(first, 1u, height, 0u, 512u, 0);
            height = 3u;
            std::vector<uint8_t> second = field({0x20u, 0x40u, 0x60u});
            blend.apply(second, 1u, height, 80u, 512u, 1);
            t.IsTrue(!blend.currentOnTop, "a parity 1 field goes on the odd rows");
            // a pair whose combing says the opposite once does not swap the order
            height = 3u;
            std::vector<uint8_t> contrary = field({0x00u, 0x20u, 0x40u});
            blend.apply(contrary, 1u, height, 0u, 512u, 0);
            t.IsTrue(blend.currentOnTop, "a single contrary pair keeps parity 0 on the top rows");

            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            GSRegisters priv{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &priv);
            auto backend = std::make_unique<FieldBackend>();
            FieldBackend &fields = *backend;
            const auto scanned = [&](uint64_t sequence, uint8_t value, uint64_t buffer, bool withPrevious, uint8_t before)
            {
                PresentationFrame frame;
                frame.width = 1u;
                frame.height = 3u;
                frame.pixels = field({value, value, value});
                frame.fieldSequence = sequence;
                frame.fieldParity = static_cast<uint32_t>(sequence & 1u);
                frame.fieldBuffer = buffer;
                if (withPrevious)
                {
                    frame.previousPixels = field({before, before, before});
                    frame.previousParity = static_cast<uint32_t>((sequence - 1u) & 1u);
                    frame.previousBuffer = buffer == 0u ? 80u : 0u;
                }
                return frame;
            };
            fields.frames.push_back(scanned(1u, 0x10u, 0u, false, 0u));
            fields.frames.push_back(scanned(3u, 0x30u, 0u, true, 0x20u)); // field 2 was skipped by the host
            gs.setRasterBackend(std::move(backend));
            priv.pmode = 1u;
            priv.smode2 = 3u;
            gs.latchHostPresentationFrame();
            gs.latchHostPresentationFrame();
            std::vector<uint8_t> pixels;
            uint32_t width = 0u, height2 = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(pixels, width, height2), "the woven picture should be latched");
            t.Equals(height2, 6u, "two fields woven at twice the height");
            bool neighbours = !pixels.empty();
            for (size_t i = 0; i < pixels.size(); i += 4u)
                neighbours = neighbours && pixels[i] >= 0x20u; // only fields 2 and 3, never field 1
            t.IsTrue(neighbours, "field 3 should be woven with field 2, the one the host skipped, not with field 1");
        });

        // MKSM: with no frame to present the window keeps the last picture for a moment, then shows black; upstream filled
        // it with magenta, which flashed through the game's screen changes.
        tc.Run("the host keeps the last picture for a moment when there is no frame, then shows black", [](TestCase &t)
        {
            t.IsTrue(ps2HostKeepsLastPicture(true, 1u), "a missing frame right after a picture keeps the picture");
            t.IsTrue(ps2HostKeepsLastPicture(true, kPs2HoldMissingFrames), "up to the hold limit");
            t.IsTrue(!ps2HostKeepsLastPicture(true, kPs2HoldMissingFrames + 1u), "then black");
            t.IsTrue(!ps2HostKeepsLastPicture(false, 1u), "with no picture yet, black");
        });

        // MKSM: sceGsSetDefDispEnv fills PMODE and SMODE2 like libgraph, so that sceGsPutDispEnv of a fresh
        // structure enables a display circuit.
        tc.Run("sceGsSetDefDispEnv enables read circuit 2 and sets SMODE2 from the video mode", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);

            R5900Context resetCtx{};
            setRegU32(resetCtx, 4, 0u); // reset
            setRegU32(resetCtx, 5, 1u); // interlaced
            setRegU32(resetCtx, 6, 3u); // PAL
            setRegU32(resetCtx, 7, 1u); // frame mode
            ps2_stubs::sceGsResetGraph(rdram.data(), &resetCtx, &runtime);

            constexpr uint32_t kEnv = 0x00012000u;
            R5900Context ctx{};
            setRegU32(ctx, 4, kEnv);
            setRegU32(ctx, 5, 0u);   // PSMCT32
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 256u);
            setRegU32(ctx, 29, 0x00020000u);
            ps2_stubs::sceGsSetDefDispEnv(rdram.data(), &ctx, &runtime);

            uint64_t env[5] = {};
            std::memcpy(env, rdram.data() + kEnv, sizeof(env));
            t.Equals(env[0], 0x66ull, "PMODE should enable read circuit 2 as libgraph does");
            t.Equals(env[1], 3ull, "SMODE2 should be interlaced frame mode");
            t.IsTrue(env[2] != 0u && env[3] != 0u, "DISPFB and DISPLAY should still be filled");
        });

        tc.Run("sceGsResetGraph frees its temporary GIF packet", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 1u);
            setRegU32(ctx, 6, 2u);
            setRegU32(ctx, 7, 1u);
            ps2_stubs::sceGsResetGraph(rdram.data(), &ctx, &runtime);

            t.Equals(static_cast<int32_t>(getRegU32Test(ctx, 2)), 0,
                     "sceGsResetGraph should succeed in reset mode");
            expectGuestHeapReusable(t, runtime,
                                    "sceGsResetGraph should free its temporary GIF packet");
        });

        tc.Run("sceGsSyncV resumes through the scheduler with deterministic field parity", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);

            R5900Context resetCtx{};
            setRegU32(resetCtx, 4, 0u);
            setRegU32(resetCtx, 5, 1u);
            setRegU32(resetCtx, 6, 2u);
            setRegU32(resetCtx, 7, 1u);
            ps2_stubs::sceGsResetGraph(rdram.data(), &resetCtx, &runtime);
            runtime.registerFunction(kGsSyncWait0Pc, testGsSyncWait0);
            runtime.registerFunction(kGsSyncResume0Pc, testGsSyncResume0);
            runtime.registerFunction(kGsSyncWait1Pc, testGsSyncWait1);
            runtime.registerFunction(kGsSyncResume1Pc, testGsSyncResume1);
            g_gsSyncFirstField.store(-1, std::memory_order_release);
            g_gsSyncSecondField.store(-1, std::memory_order_release);

            R5900Context mainContext{};
            mainContext.pc = kGsSyncWait0Pc;
            runtime.eeScheduler().reset(rdram.data(), mainContext);
            runtime.eeScheduler().run();

            t.Equals(g_gsSyncFirstField.load(std::memory_order_acquire), 0,
                     "first interlaced VBlank should report even field");
            t.Equals(g_gsSyncSecondField.load(std::memory_order_acquire), 1,
                     "second interlaced VBlank should report odd field");
        });

        tc.Run("sceGsSyncVCallback runs as a scheduler invocation on its callback stack", [](TestCase &t)
        {
            g_gsSyncCallbackHits.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackLastTick.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackSp.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackGp.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackPrevious.store(0xFFFFFFFFu, std::memory_order_relaxed);

            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            runtime.configureGuestHeap(0x01F00000u, 0x01F00000u);
            runtime.registerFunction(kGsCallbackMainPc, testGsCallbackMain);
            runtime.registerFunction(kGsCallbackResumePc, testGsCallbackResume);
            runtime.registerFunction(kGsCallbackPc, testGsSyncVCallback);

            R5900Context mainContext{};
            mainContext.pc = kGsCallbackMainPc;
            runtime.eeScheduler().reset(rdram.data(), mainContext);
            runtime.eeScheduler().run();

            t.Equals(g_gsSyncCallbackPrevious.load(std::memory_order_acquire), 0u,
                     "first callback registration should return no previous callback");
            t.Equals(g_gsSyncCallbackHits.load(std::memory_order_acquire), 1u,
                     "the callback should execute once at the next VBlank boundary");
            t.IsTrue(g_gsSyncCallbackLastTick.load(std::memory_order_acquire) > 0u,
                     "VSync callback should receive a positive tick value");
            t.Equals(g_gsSyncCallbackGp.load(std::memory_order_acquire), kGsCallbackGp,
                     "callback invocation should preserve the registered GP");
            t.IsTrue(g_gsSyncCallbackSp.load(std::memory_order_acquire) >= 0x01F00000u,
                     "callback invocation should use the reserved async stack pool");
            t.IsTrue(g_gsSyncCallbackSp.load(std::memory_order_acquire) != kGsCallbackCallerSp,
                     "callback invocation must not reuse the caller stack");
        });

        tc.Run("GS T4HL/T4HH shared-plane upload preserves both index planes via RMW", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kDbp = 64u;
            constexpr uint32_t kDbw = 1u;
            constexpr uint32_t kRrw = 8u;
            constexpr uint32_t kRrh = 8u;
            constexpr uint64_t kRect = (static_cast<uint64_t>(kRrw) << 0) | (static_cast<uint64_t>(kRrh) << 32);

            // Two independent, differing index patterns for the T4HL and T4HH planes.
            auto indexA = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 3u + y * 5u + 1u) & 0xFu);
            };
            auto indexB = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 7u + y * 2u + 9u) & 0xFu);
            };

            auto buildPacked = [&](const auto &indexFn) -> std::vector<uint8_t>
            {
                std::vector<uint8_t> packed((kRrw * kRrh) / 2u, 0u);
                for (uint32_t y = 0; y < kRrh; ++y)
                {
                    for (uint32_t x = 0; x < kRrw; x += 2u)
                    {
                        const uint8_t lo = indexFn(x, y) & 0xFu;
                        const uint8_t hi = indexFn(x + 1u, y) & 0xFu;
                        packed[(y * kRrw + x) / 2u] = static_cast<uint8_t>(lo | (hi << 4));
                    }
                }
                return packed;
            };

            const std::vector<uint8_t> packedA = buildPacked(indexA);
            const std::vector<uint8_t> packedB = buildPacked(indexB);

            constexpr uint64_t kUploadHLBitblt =
                (static_cast<uint64_t>(kDbp) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);
            constexpr uint64_t kUploadHHBitblt =
                (static_cast<uint64_t>(kDbp) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HH) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadHLBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetA;
            appendU64(packetA, makeGifTag(static_cast<uint16_t>(packedA.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetA, 0ull);
            packetA.insert(packetA.end(), packedA.begin(), packedA.end());
            gs.processGIFPacket(packetA.data(), static_cast<uint32_t>(packetA.size()));

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadHHBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetB;
            appendU64(packetB, makeGifTag(static_cast<uint16_t>(packedB.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetB, 0ull);
            packetB.insert(packetB.end(), packedB.begin(), packedB.end());
            gs.processGIFPacket(packetB.data(), static_cast<uint32_t>(packetB.size()));

            bool planesMatch = true;
            bool memReadersMatch = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbp, kDbw, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));

                    const uint8_t expectedA = indexA(x, y);
                    const uint8_t expectedB = indexB(x, y);
                    const uint8_t gotA = static_cast<uint8_t>((word >> 24) & 0xFu);
                    const uint8_t gotB = static_cast<uint8_t>((word >> 28) & 0xFu);
                    if (gotA != expectedA || gotB != expectedB)
                        planesMatch = false;

                    const uint32_t memA = GSMem::ReadP4HL(vram.data(), kDbp, kDbw, x, y);
                    const uint32_t memB = GSMem::ReadP4HH(vram.data(), kDbp, kDbw, x, y);
                    if (memA != expectedA || memB != expectedB)
                        memReadersMatch = false;
                }
            }
            t.IsTrue(planesMatch,
                     "T4HL and T4HH uploads to the same shared CT32 word must not clobber each other's nibble");
            t.IsTrue(memReadersMatch,
                     "GSMem::ReadP4HL/ReadP4HH should agree with the raw shared-word nibble extraction");

            // --- T8H coverage: full-byte upload, round-trip via GSMem::ReadP8H, and the
            // --- clobber interaction when a later T4HL nibble upload lands on the same word.

            constexpr uint32_t kDbpT8H = 128u;
            constexpr uint32_t kDbwT8H = 1u;

            // Full 0..255 range so both nibbles of the uploaded byte vary independently.
            auto byteT8H = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 11u + y * 13u + 7u) & 0xFFu);
            };

            std::vector<uint8_t> packedT8H(kRrw * kRrh, 0u);
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    packedT8H[y * kRrw + x] = byteT8H(x, y);
                }
            }

            constexpr uint64_t kUploadT8HBitblt =
                (static_cast<uint64_t>(kDbpT8H) << 32) |
                (static_cast<uint64_t>(kDbwT8H) << 48) |
                (static_cast<uint64_t>(GS_PSM_T8H) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadT8HBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetT8H;
            appendU64(packetT8H, makeGifTag(static_cast<uint16_t>(packedT8H.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetT8H, 0ull);
            packetT8H.insert(packetT8H.end(), packedT8H.begin(), packedT8H.end());
            gs.processGIFPacket(packetT8H.data(), static_cast<uint32_t>(packetT8H.size()));

            bool t8hByteMatches = true;
            bool t8hMemReaderMatches = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbpT8H, kDbwT8H, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));

                    const uint8_t expected = byteT8H(x, y);
                    const uint8_t got = static_cast<uint8_t>((word >> 24) & 0xFFu);
                    if (got != expected)
                        t8hByteMatches = false;

                    const uint32_t memByte = GSMem::ReadP8H(vram.data(), kDbpT8H, kDbwT8H, x, y);
                    if (memByte != expected)
                        t8hMemReaderMatches = false;
                }
            }
            t.IsTrue(t8hByteMatches,
                     "T8H upload must land the full byte in bits 24-31 of the shared CT32 word");
            t.IsTrue(t8hMemReaderMatches,
                     "GSMem::ReadP8H should agree with the raw shared-word byte extraction after a T8H upload");

            // Clobber interaction: upload a T8H byte plane, then upload a T4HL nibble plane to
            // the same shared word. WriteP4HL's nibble RMW should overwrite bits 24-27 with the
            // new nibble while preserving bits 28-31 (the T8H byte's high nibble).
            constexpr uint32_t kDbpMix = 192u;
            constexpr uint32_t kDbwMix = 1u;

            auto byteMix = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 7u + y * 5u + 3u) & 0xFFu);
            };
            auto nibbleN = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 3u + y + 1u) & 0xFu);
            };

            std::vector<uint8_t> packedMixT8H(kRrw * kRrh, 0u);
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    packedMixT8H[y * kRrw + x] = byteMix(x, y);
                }
            }

            constexpr uint64_t kUploadMixT8HBitblt =
                (static_cast<uint64_t>(kDbpMix) << 32) |
                (static_cast<uint64_t>(kDbwMix) << 48) |
                (static_cast<uint64_t>(GS_PSM_T8H) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadMixT8HBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetMixT8H;
            appendU64(packetMixT8H,
                      makeGifTag(static_cast<uint16_t>(packedMixT8H.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetMixT8H, 0ull);
            packetMixT8H.insert(packetMixT8H.end(), packedMixT8H.begin(), packedMixT8H.end());
            gs.processGIFPacket(packetMixT8H.data(), static_cast<uint32_t>(packetMixT8H.size()));

            std::vector<uint8_t> packedMixNibble((kRrw * kRrh) / 2u, 0u);
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; x += 2u)
                {
                    const uint8_t lo = nibbleN(x, y) & 0xFu;
                    const uint8_t hi = nibbleN(x + 1u, y) & 0xFu;
                    packedMixNibble[(y * kRrw + x) / 2u] = static_cast<uint8_t>(lo | (hi << 4));
                }
            }

            constexpr uint64_t kUploadMixHLBitblt =
                (static_cast<uint64_t>(kDbpMix) << 32) |
                (static_cast<uint64_t>(kDbwMix) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadMixHLBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetMixNibble;
            appendU64(packetMixNibble,
                      makeGifTag(static_cast<uint16_t>(packedMixNibble.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetMixNibble, 0ull);
            packetMixNibble.insert(packetMixNibble.end(), packedMixNibble.begin(), packedMixNibble.end());
            gs.processGIFPacket(packetMixNibble.data(), static_cast<uint32_t>(packetMixNibble.size()));

            bool mixClobberMatches = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbpMix, kDbwMix, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));

                    const uint8_t gotLow = static_cast<uint8_t>((word >> 24) & 0xFu);
                    const uint8_t gotHigh = static_cast<uint8_t>((word >> 28) & 0xFu);
                    const uint8_t expectedLow = nibbleN(x, y);
                    const uint8_t expectedHigh = static_cast<uint8_t>((byteMix(x, y) >> 4) & 0xFu);
                    if (gotLow != expectedLow || gotHigh != expectedHigh)
                        mixClobberMatches = false;
                }
            }
            t.IsTrue(mixClobberMatches,
                     "T4HL nibble upload over a T8H byte must overwrite bits 24-27 with the nibble and preserve "
                     "bits 28-31 from the T8H byte's high nibble");
        });

        tc.Run("GS T4HL/T4HH sampling reads only its own plane through independent CLUTs", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbpA = 128u;
            constexpr uint32_t kClutCbpB = 192u;
            constexpr uint8_t kIndexA = 4u; // T4HL plane index at the sampled texel (0..7 -> identity swizzle)
            constexpr uint8_t kIndexB = 0u; // T4HH plane index at the sampled texel; must differ from kIndexA

            // Shared CT32 word at texel (0,0): T4HL nibble occupies bits 24-27, T4HH bits 28-31.
            const uint32_t sharedWordOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            const uint32_t sharedWord =
                (static_cast<uint32_t>(kIndexB) << 28) | (static_cast<uint32_t>(kIndexA) << 24);
            std::memcpy(vram.data() + sharedWordOff, &sharedWord, sizeof(sharedWord));

            constexpr uint32_t kExpectedColorA = 0x800000FFu; // RGBA = (255,0,0,128)
            constexpr uint32_t kExpectedColorB = 0x8000FF00u; // RGBA = (0,255,0,128)
            constexpr uint32_t kDistractorColor = 0x800000AAu;

            // Place each plane's expected color at its own CLUT's entry for the sampled index.
            const uint32_t clutAOff = GSPSMCT32::addrPSMCT32(kClutCbpA, 1u, kIndexA, 0u);
            const uint32_t clutBOff = GSPSMCT32::addrPSMCT32(kClutCbpB, 1u, kIndexB, 0u);
            std::memcpy(vram.data() + clutAOff, &kExpectedColorA, sizeof(kExpectedColorA));
            std::memcpy(vram.data() + clutBOff, &kExpectedColorB, sizeof(kExpectedColorB));

            // Seed distractor entries at the *other* plane's index in each CLUT so that a
            // cross-plane nibble read (a bug reading the wrong plane, or the wrong CLUT) would
            // resolve to a non-matching color instead of accidentally matching by coincidence.
            const uint32_t clutADistractorOff = GSPSMCT32::addrPSMCT32(kClutCbpA, 1u, kIndexB, 0u);
            const uint32_t clutBDistractorOff = GSPSMCT32::addrPSMCT32(kClutCbpB, 1u, kIndexA, 0u);
            std::memcpy(vram.data() + clutADistractorOff, &kDistractorColor, sizeof(kDistractorColor));
            std::memcpy(vram.data() + clutBDistractorOff, &kDistractorColor, sizeof(kDistractorColor));

            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |  // TME
                (1ull << 8);   // FST

            const uint64_t kTex0HL =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbpA) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 61);

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0HL);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelHL = 0u;
            std::memcpy(&pixelHL, vram.data(), sizeof(pixelHL));
            t.Equals(pixelHL, kExpectedColorA,
                     "T4HL sampling should resolve through its own CLUT plane, unaffected by the co-resident T4HH nibble");

            const uint64_t kTex0HH =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4HH) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbpB) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 61);

            gs.writeRegister(GS_REG_TEX0_1, kTex0HH);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelHH = 0u;
            std::memcpy(&pixelHH, vram.data(), sizeof(pixelHH));
            t.Equals(pixelHH, kExpectedColorB,
                     "T4HH sampling should resolve through its own CLUT plane, unaffected by the co-resident T4HL nibble");
        });

        tc.Run("GS T4HL upload deactivates the transfer at total_pixels and discards excess bytes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kDbw = 1u;
            constexpr uint32_t kRrw = 8u;
            constexpr uint32_t kRrh = 8u;
            constexpr uint64_t kRect = (static_cast<uint64_t>(kRrw) << 0) | (static_cast<uint64_t>(kRrh) << 32);

            auto buildPacked = [&](const auto &indexFn) -> std::vector<uint8_t>
            {
                std::vector<uint8_t> packed((kRrw * kRrh) / 2u, 0u);
                for (uint32_t y = 0; y < kRrh; ++y)
                {
                    for (uint32_t x = 0; x < kRrw; x += 2u)
                    {
                        const uint8_t lo = indexFn(x, y) & 0xFu;
                        const uint8_t hi = indexFn(x + 1u, y) & 0xFu;
                        packed[(y * kRrw + x) / 2u] = static_cast<uint8_t>(lo | (hi << 4));
                    }
                }
                return packed;
            };

            // --- First transfer: an ~8x oversized IMAGE payload (256 bytes / 16 qwords) for a
            // rect that only needs 32 bytes (64 texels). The first 32 bytes carry a known
            // pattern; the remaining 224 bytes are a 0xFF sentinel that must be discarded.
            constexpr uint32_t kDbp1 = 0u;
            constexpr uint64_t kUploadBitblt1 =
                (static_cast<uint64_t>(kDbp1) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);

            auto indexPattern1 = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x + y * 3u + 2u) & 0xFu);
            };
            const std::vector<uint8_t> packed1 = buildPacked(indexPattern1);
            t.Equals(packed1.size(), static_cast<size_t>(32), "sanity: packed rect should be 32 bytes (64 texels)");

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadBitblt1);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            constexpr uint32_t kOversizedBytes = 256u; // 16 qwords, 8x the required 32 bytes
            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(static_cast<uint16_t>(kOversizedBytes / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const size_t payloadOffset = packet.size();
            packet.resize(payloadOffset + kOversizedBytes, 0xFFu);
            std::memcpy(packet.data() + payloadOffset, packed1.data(), packed1.size());
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            const GSDebugSnapshot snap1 = gs.getDebugSnapshot();
            t.Equals(snap1.transferCopiedPixels, 64u, "T4HL transfer should stop after copying exactly rrw*rrh texels");
            t.Equals(snap1.trxdir, 3u, "T4HL transfer should deactivate (trxdir=3) once total_pixels is reached");

            bool pattern1Ok = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbp1, kDbw, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));
                    if (((word >> 24) & 0xFu) != indexPattern1(x, y))
                        pattern1Ok = false;
                }
            }
            t.IsTrue(pattern1Ok,
                     "the first 64 texels of the oversized T4HL transfer should match the known pattern; sentinel bytes must not leak in");

            // --- Second, correctly-sized transfer to a different DBP: proves the discarded
            // excess bytes from the first transfer were not mis-accounted into later state.
            constexpr uint32_t kDbp2 = 128u;
            constexpr uint64_t kUploadBitblt2 =
                (static_cast<uint64_t>(kDbp2) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);

            auto indexPattern2 = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 5u + y + 3u) & 0xFu);
            };
            const std::vector<uint8_t> packed2 = buildPacked(indexPattern2);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadBitblt2);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet2;
            appendU64(packet2, makeGifTag(static_cast<uint16_t>(packed2.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packet2, 0ull);
            packet2.insert(packet2.end(), packed2.begin(), packed2.end());
            gs.processGIFPacket(packet2.data(), static_cast<uint32_t>(packet2.size()));

            const GSDebugSnapshot snap2 = gs.getDebugSnapshot();
            t.Equals(snap2.transferCopiedPixels, 64u, "second, correctly-sized T4HL transfer should copy exactly rrw*rrh texels");
            t.Equals(snap2.trxdir, 3u, "second T4HL transfer should also deactivate cleanly");

            bool pattern2Ok = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbp2, kDbw, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));
                    if (((word >> 24) & 0xFu) != indexPattern2(x, y))
                        pattern2Ok = false;
                }
            }
            t.IsTrue(pattern2Ok,
                     "second T4HL transfer to a different DBP should be byte-correct, proving the discarded excess bytes from the first transfer did not leak into subsequent transfer state");
        });
        // MKSM: the GS on its own thread (patch 0047).
        tc.Run("the threaded GS backend runs the queued commands in order on its own thread, with copies of their data",
               [](TestCase &t)
        {
            auto recorder = std::make_unique<RecordingGsBackend>();
            RecordingGsBackend &record = *recorder;
            auto gs = CreateThreadedGSBackend(std::move(recorder), 4096u); // a small ring: it wraps and fills up
            uint32_t expected = 0;
            for (uint32_t i = 0; i < 2000u; ++i)
            {
                std::vector<uint8_t> packet(16u * (1u + i % 7u), static_cast<uint8_t>(i));
                gs->ProcessGIF(1u + i % 3u, packet.data(), static_cast<uint32_t>(packet.size()));
                std::fill(packet.begin(), packet.end(), uint8_t{0xFF}); // the queue holds its own copy
                ++expected;
                if (i % 10u == 0u)
                {
                    gs->WriteRegisterRaw(static_cast<uint8_t>(i & 0x7Fu), 0x1234500000000000ull | i);
                    ++expected;
                }
                if (i % 100u == 0u)
                {
                    GSPresentationRequest request{};
                    request.field = i & 1u;
                    request.vsyncTick = i;
                    gs->VBlank(request);
                    gs->Flush();
                    expected += 2u;
                }
            }
            t.Equals(gs->ConsumeLocalToHostBytes(nullptr, 0u), expected,
                     "a readback should wait until every command queued before it has run");
            bool ordered = record.events.size() == expected;
            bool copied = true;
            bool otherThread = true;
            size_t e = 0;
            for (uint32_t i = 0; ordered && i < 2000u; ++i)
            {
                const auto &gif = record.events[e++];
                ordered = ordered && gif.op == 1 && gif.small == 1u + i % 3u;
                copied = copied && gif.data.size() == 16u * (1u + i % 7u) &&
                         std::all_of(gif.data.begin(), gif.data.end(),
                                     [&](uint8_t b) { return b == static_cast<uint8_t>(i); });
                otherThread = otherThread && gif.thread != std::this_thread::get_id();
                if (i % 10u == 0u)
                {
                    const auto &reg = record.events[e++];
                    ordered = ordered && reg.op == 2 && reg.small == (i & 0x7Fu) &&
                              reg.arg == (0x1234500000000000ull | i);
                }
                if (i % 100u == 0u)
                {
                    const auto &vblank = record.events[e++];
                    ordered = ordered && vblank.op == 3 && vblank.small == (i & 1u) && vblank.arg == i;
                    ordered = ordered && record.events[e++].op == 4;
                }
            }
            t.IsTrue(ordered, "the commands should run in the order they were queued");
            t.IsTrue(copied, "each GIF packet should run with the data it had when it was queued");
            t.IsTrue(otherThread, "the commands should run on the GS thread, not the caller's");
        });

        // MKSM: patch 0058, the worker spins a moment before it sleeps
        tc.Run("the threaded GS backend runs packets that come while it spins and after it sleeps", [](TestCase &t)
        {
            auto recorder = std::make_unique<RecordingGsBackend>();
            RecordingGsBackend &record = *recorder;
            auto gs = CreateThreadedGSBackend(std::move(recorder), 4096u);
            std::vector<uint8_t> packet(32u, uint8_t{1});
            gs->ProcessGIF(1u, packet.data(), static_cast<uint32_t>(packet.size()));
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            gs->ProcessGIF(2u, packet.data(), static_cast<uint32_t>(packet.size()));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            gs->ProcessGIF(3u, packet.data(), static_cast<uint32_t>(packet.size()));
            t.Equals(gs->ConsumeLocalToHostBytes(nullptr, 0u), 3u, "all three packets should have run");
            t.IsTrue(record.events.size() == 3u && record.events[0].small == 1u && record.events[1].small == 2u &&
                         record.events[2].small == 3u,
                     "the packets should run in order");
        });

        tc.Run("picture settings reach the raster backend, also through the threaded GS backend", [](TestCase &t)
        {
            // MKSM: a settings menu changes super-sampling and the progressive scanout while the game runs
            struct PictureBackend final : GSRasterBackend
            {
                uint32_t samples = 0u;
                bool progressive = false;
                int calls = 0;
                void Initialize(uint8_t *, uint32_t) override {}
                void Reset() override {}
                void Submit(const GSPrimitiveBatch &) override {}
                void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override {}
                void BeginTransfer(const GSTransferCommand &) override {}
                void UploadImage(const uint8_t *, uint32_t) override {}
                void Flush() override {}
                void TextureFlush() override {}
                void Sync(GSSyncReason) override {}
                PresentationFrame Present(const GSPresentationRequest &) override { return {}; }
                bool ClearFramebuffer(const GSContext &, uint32_t) override { return true; }
                uint32_t ConsumeLocalToHostBytes(uint8_t *, uint32_t) override { return 0u; }
                uint32_t ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const override { return 0u; }
                void WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override {}
                void SnapshotVram(std::vector<uint8_t> &out) const override { out.assign(4u * 1024u * 1024u, 0u); }
                GSTransferSnapshot GetTransferSnapshot() const override { return {}; }
                void SetPictureSettings(uint32_t s, bool p) override
                {
                    samples = s;
                    progressive = p;
                    ++calls;
                }
            };
            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            GSRegisters priv{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &priv);
            auto backend = std::make_unique<PictureBackend>();
            PictureBackend &direct = *backend;
            gs.setRasterBackend(std::move(backend));
            gs.setPictureSettings(4u, true);
            t.IsTrue(direct.calls == 1 && direct.samples == 4u && direct.progressive,
                     "the GS should hand the settings to its backend");

            auto inner = std::make_unique<PictureBackend>();
            PictureBackend &wrapped = *inner;
            auto threaded = CreateThreadedGSBackend(std::move(inner), 4096u);
            threaded->SetPictureSettings(16u, false);
            t.IsTrue(wrapped.calls == 1 && wrapped.samples == 16u && !wrapped.progressive,
                     "the threaded GS backend should hand them to the backend it wraps");
        });

        tc.Run("the threaded GS backend runs a packet too large for its ring itself, after the ones before it",
               [](TestCase &t)
        {
            auto recorder = std::make_unique<RecordingGsBackend>();
            RecordingGsBackend &record = *recorder;
            auto gs = CreateThreadedGSBackend(std::move(recorder), 4096u);
            std::vector<uint8_t> small(64u, uint8_t{1});
            std::vector<uint8_t> large(3072u, uint8_t{2});
            gs->ProcessGIF(1u, small.data(), static_cast<uint32_t>(small.size()));
            gs->ProcessGIF(2u, large.data(), static_cast<uint32_t>(large.size()));
            gs->ProcessGIF(3u, small.data(), static_cast<uint32_t>(small.size()));
            t.Equals(gs->ConsumeLocalToHostBytes(nullptr, 0u), 3u, "all three packets should have run");
            t.IsTrue(record.events.size() == 3u && record.events[0].small == 1u && record.events[1].small == 2u &&
                         record.events[1].data.size() == 3072u && record.events[2].small == 3u,
                     "the large packet should run between the two small ones");
        });

        // MKSM: patch 0101, texture overlays
        tc.Run("an overlay cell is cleared and its picture drawn fitted, centred, with the PS2's alpha", [](TestCase &t)
        {
            using namespace GSTextureOverlay;
            std::vector<uint8_t> page(16u * 16u * 4u, uint8_t{50});
            Set set;
            Cell cell;
            cell.u0 = 0.0f, cell.v0 = 0.0f, cell.u1 = 0.5f, cell.v1 = 0.25f; // 8x4 texels
            cell.width = 2, cell.height = 2;
            cell.rgba = {255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255};
            set.cells.push_back(cell);
            compose(page, 16u, 16u, set);
            auto px = [&](uint32_t x, uint32_t y) { return &page[(size_t(y) * 16u + x) * 4u]; };
            t.IsTrue(px(0, 0)[3] == 0 && px(1, 2)[3] == 0, "the cell's sides outside the 4x4 picture should be cleared");
            t.IsTrue(px(4, 2)[0] == 255 && px(4, 2)[1] == 0 && px(4, 2)[3] == 128,
                     "the picture should sit in the middle of the cell, opaque as 128");
            t.IsTrue(px(8, 0)[0] == 50 && px(0, 4)[3] == 50, "texels outside the cell should stay");
        });

        tc.Run("overlays are found by texture and palette hash, each change counted", [](TestCase &t)
        {
            using namespace GSTextureOverlay;
            const uint32_t before = generation();
            auto set = std::make_shared<Set>();
            set->cells.push_back(Cell{});
            GSTextureOverlay::set(0x1234u, 0x5678u, set);
            t.IsTrue(find(0x1234u, 0x5678u) != nullptr && find(0x1234u, 0u) == nullptr, "found by both hashes only");
            GSTextureOverlay::set(0x1234u, 0x5678u, nullptr);
            t.IsTrue(find(0x1234u, 0x5678u) == nullptr, "removed");
            t.Equals(generation() - before, 2u, "each change should be counted");
        });

        tc.Run("a texture's base picture is read from GS memory and scaled up", [](TestCase &t)
        {
            using namespace GSTextureOverlay;
            std::vector<uint8_t> vram(GSTextureHash::kVramSize, 0);
            // a 2x2 CT32 texture at block 0, buffer width 64: its four texels in the first block's first column
            const uint32_t texels[4] = {0x80FF0000u, 0x8000FF00u, 0x800000FFu, 0x40FFFFFFu};
            GSTextureHash::Layout l;
            GSTextureHash::layoutOf(GSTextureHash::PSM_CT32, l);
            for (uint32_t i = 0; i < 4; ++i)
                std::memcpy(&vram[GSTextureHash::addressCT32(l, 0, 1, i & 1, i >> 1)], &texels[i], 4);
            const uint64_t tex0 = (uint64_t(1) << 14) | (uint64_t(1) << 26) | (uint64_t(1) << 30); // TBW 1, 2x2, CT32
            std::vector<uint8_t> out;
            uint32_t w = 0, h = 0;
            t.IsTrue(decodeBase(vram.data(), tex0, 0, 0, out, w, h) && w == 2 && h == 2, "a 2x2 picture");
            t.IsTrue(out[0] == 0x00 && out[2] == 0xFF && out[3] == 0x80 && out[15] == 0x40, "texels as RGBA, PS2 alpha");
            upscale(out, w, h, 4);
            t.IsTrue(w == 8 && h == 8 && out[3] == 0x80, "scaled 4x, the corners keep their texel");
        });

        // MKSM: patch 0102, the native backend's rules
        tc.Run("native backend: the GS blend equations map to fixed-function blending", [](TestCase &t)
        {
            using namespace GSNative;
            auto alpha = [](uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t fix = 0)
            { return uint64_t(a | b << 2 | c << 4 | d << 6) | uint64_t(fix) << 32; };
            Blend x = blendOf(alpha(0, 1, 0, 1)); // (Cs-Cd)*As+Cd
            t.IsTrue(x.src == Factor::C && x.dst == Factor::OneMinusC && x.equation == Equation::Add &&
                         x.c == Source::As && x.exact, "(Cs-Cd)*As+Cd is a mix by source alpha");
            x = blendOf(alpha(0, 2, 1, 1)); // (Cs-0)*Ad+Cd
            t.IsTrue(x.src == Factor::C && x.dst == Factor::One && x.c == Source::Ad, "(Cs-0)*Ad+Cd adds");
            x = blendOf(alpha(2, 0, 2, 1, 0x13)); // (0-Cs)*FIX+Cd
            t.IsTrue(x.equation == Equation::ReverseSubtract && x.src == Factor::C && x.dst == Factor::One &&
                         x.c == Source::Fix && x.fix == 0x13, "(0-Cs)*FIX+Cd subtracts from the target");
            x = blendOf(alpha(0, 1, 2, 2, 0x80)); // (Cs-Cd)*FIX+0
            t.IsTrue(x.equation == Equation::Subtract && x.src == Factor::C && x.dst == Factor::C,
                     "(Cs-Cd)*FIX+0 subtracts the target");
            x = blendOf(alpha(2, 2, 2, 1)); // (0-0)*FIX+Cd
            t.IsTrue(x.src == Factor::Zero && x.dst == Factor::One, "(0-0)*FIX+Cd keeps the target");
            x = blendOf(alpha(0, 2, 2, 2)); // (Cs-0)*FIX+0
            t.IsTrue(x.src == Factor::C && x.dst == Factor::Zero, "(Cs-0)*FIX+0 scales the source");
            x = blendOf(alpha(0, 1, 0, 0)); // (Cs-Cd)*As+Cs: 1 + As
            t.IsTrue(!x.exact, "(Cs-Cd)*As+Cs is approximated");
        });

        tc.Run("native backend: a rectangle covers the pages of its format", [](TestCase &t)
        {
            std::vector<uint32_t> pages;
            GSNative::pagesOfRect(0, 10, GS_PSM_CT32, 0, 0, 640, 224, pages); // a 640x224 field buffer
            t.Equals(pages.size(), size_t(70), "640x224 CT32 is 70 pages");
            pages.clear();
            GSNative::pagesOfRect(0x46 * 32, 10, GS_PSM_CT32, 0, 0, 64, 32, pages);
            t.IsTrue(pages.size() == 1 && pages[0] == 0x46, "one page at FBP 0x46");
            pages.clear();
            GSNative::pagesOfRect(0x2000, 4, GS_PSM_T8, 0, 0, 256, 128, pages); // T8 pages are 128x64
            t.Equals(pages.size(), size_t(4), "a 256x128 T8 texture is 4 pages");
            pages.clear();
            GSNative::pagesOfRect(0x2001, 4, GS_PSM_T8, 0, 0, 128, 64, pages);
            t.Equals(pages.size(), size_t(2), "a base inside a page reaches into the next");
        });

        tc.Run("native backend: the shown rectangle of a field buffer", [](TestCase &t)
        {
            const uint64_t dispfb = 0x46u | (10u << 9);
            const uint64_t display = (uint64_t(2559) << 32) | (uint64_t(447) << 44) | (uint64_t(3) << 23);
            GSNative::DisplayRect r = GSNative::displayRect(dispfb, display, 3u);
            t.IsTrue(r.fbp == 0x46 && r.fbw == 10 && r.width == 640 && r.height == 224 && r.fieldBuffer,
                     "interlaced FFMD: 640x224, a field buffer");
            r = GSNative::displayRect(dispfb, display, 1u);
            t.IsTrue(r.height == 448 && !r.fieldBuffer, "interlaced frame: 448 lines");
        });

        // MKSM: the review of the native backend (docs/research/2026-12-14-native-renderer-review.md)
        tc.Run("native backend: the blend factor's input", [](TestCase &t)
        {
            using namespace GSNative;
            t.IsTrue(blendInput(Factor::Zero, Source::As) == BlendInput::Zero && blendInput(Factor::One, Source::Fix) == BlendInput::One,
                     "zero and one do not depend on C");
            t.IsTrue(blendInput(Factor::C, Source::As) == BlendInput::Src1Alpha, "As: the dual-source alpha, before FBA");
            t.IsTrue(blendInput(Factor::C, Source::Ad) == BlendInput::DstAlpha, "Ad: the target's alpha");
            t.IsTrue(blendInput(Factor::C, Source::Fix) == BlendInput::ConstantAlpha, "FIX: the blend constant");
            t.IsTrue(blendInput(Factor::OneMinusC, Source::As) == BlendInput::OneMinusSrc1Alpha, "1 - As");
            t.IsTrue(blendInput(Factor::OneMinusC, Source::Ad) == BlendInput::OneMinusDstAlpha, "1 - Ad");
            t.IsTrue(blendInput(Factor::OneMinusC, Source::Fix) == BlendInput::OneMinusConstantAlpha, "1 - FIX");
            // (Cs - Cd) * As + Cd is the usual alpha blend: source colour times As, destination times 1 - As
            const Blend usual = blendOf(0u | (1u << 2) | (0u << 4) | (1u << 6));
            t.IsTrue(blendInput(usual.src, usual.c) == BlendInput::Src1Alpha &&
                         blendInput(usual.dst, usual.c) == BlendInput::OneMinusSrc1Alpha,
                     "the usual blend reads the dual-source alpha on both sides");
        });

        tc.Run("native backend: the stored alpha and the destination alpha test agree for every alpha", [](TestCase &t)
        {
            bool agree = true, monotonic = true;
            uint8_t previous = 0;
            for (uint32_t alpha = 0; alpha < 256u; ++alpha)
            {
                const uint8_t stored = GSNative::storedAlpha(alpha);
                agree = agree && GSNative::dateBit7(stored) == (alpha >= 128u);
                monotonic = monotonic && stored >= previous;
                previous = stored;
            }
            t.IsTrue(agree, "bit 7 read from the stored alpha is the GS's bit 7, for 0 to 255");
            t.IsTrue(monotonic, "the stored alpha never decreases");
            t.Equals(static_cast<int>(GSNative::storedAlpha(127)), 253, "127 is stored as 253 (just under the threshold)");
            t.Equals(static_cast<int>(GSNative::storedAlpha(128)), 255, "128 is stored as 255");
            t.IsTrue(!GSNative::dateBit7(254) && GSNative::dateBit7(255), "the threshold: above 254");
        });

        tc.Run("native backend: the anisotropic filtering asked for (patch 0122)", [](TestCase &t)
        {
            using GSNative::anisotropyOf;
            t.IsTrue(anisotropyOf(nullptr) == 1.0f && anisotropyOf("") == 1.0f && anisotropyOf("1") == 1.0f &&
                         anisotropyOf("3") == 1.0f && anisotropyOf("32") == 1.0f && anisotropyOf("x") == 1.0f,
                     "unset, 1 and other values are off");
            t.IsTrue(anisotropyOf("2") == 2.0f && anisotropyOf("4") == 4.0f && anisotropyOf("8") == 8.0f &&
                         anisotropyOf("16") == 16.0f,
                     "2, 4, 8 and 16");
        });

        tc.Run("native backend: CLAMP's region modes (patch 0121)", [](TestCase &t)
        {
            using GSNative::regionCoord;
            t.IsTrue(regionCoord(0u, 37.25f, 8u, 15u) == 37.25f && regionCoord(1u, -3.0f, 8u, 15u) == -3.0f,
                     "repeat and clamp are left to the sampler");
            t.IsTrue(regionCoord(2u, 3.0f, 8u, 15u) == 8.5f && regionCoord(2u, 20.0f, 8u, 15u) == 15.5f &&
                         regionCoord(2u, 11.25f, 8u, 15u) == 11.25f,
                     "region clamp: within MIN..MAX, half a texel inside their edges");
            t.IsTrue(regionCoord(3u, 37.25f, 15u, 32u) == 37.25f && regionCoord(3u, 18.5f, 15u, 32u) == 34.5f,
                     "region repeat: (texel & MIN) | MAX, the position within the texel kept");
            bool inside = true;
            for (int i = -64; i < 128; ++i)
            {
                const float c = regionCoord(3u, float(i) + 0.5f, 7u, 16u);
                inside = inside && c >= 16.0f && c < 24.0f;
            }
            t.IsTrue(inside, "region repeat with MIN 7, MAX 16 stays in the texels 16..23, negative coordinates too");
        });

        tc.Run("native backend: the field vote", [](TestCase &t)
        {
            GSNative::FieldVote v;
            t.Equals(v.vote(1), 1u, "the first picture decides");
            t.Equals(v.vote(0), 0u, "a tie is field 0");
            t.Equals(v.vote(1), 1u, "the majority");
            t.Equals(v.vote(3), 1u, "the field's low bit counts");
            for (int i = 0; i < 20; ++i)
                v.vote(0);
            t.Equals(v.parity, 0u, "a change of rhythm is followed");
            GSNative::FieldVote w;
            for (int i = 0; i < 4097; ++i)
                w.vote(1);
            t.IsTrue(w.votes[1] == 2048u && w.votes[0] == 0u && w.parity == 1u, "the counts are halved above 4096");
        });

        tc.Run("native backend: the texture functions", [](TestCase &t)
        {
            const uint32_t f[4] = {0x80, 0x40, 0xFF, 0x40};
            const uint32_t tx[4] = {0x80, 0x80, 0x80, 0x80};
            uint32_t o[4];
            GSNative::textureFunction(0, true, f, tx, o);
            t.IsTrue(o[0] == 0x80 && o[1] == 0x40 && o[2] == 0xFF && o[3] == 0x40, "modulate by 0x80 keeps the colour");
            GSNative::textureFunction(1, false, f, tx, o);
            t.IsTrue(o[0] == 0x80 && o[3] == 0x40, "decal: the texture's colour, the vertex alpha without TCC");
            GSNative::textureFunction(3, true, f, tx, o);
            t.IsTrue(o[0] == 0xC0 && o[2] == 0xFF && o[3] == 0x80, "highlight 2 adds the vertex alpha, clamped");
        });
        // MKSM: a cooked backend on its own thread (patch 0114).
        tc.Run("the threaded cooked GS backend runs every call in order on one thread, with copies of their data",
               [](TestCase &t)
        {
            auto recorder = std::make_unique<RecordingCookedBackend>();
            RecordingCookedBackend &record = *recorder;
            auto gs = CreateThreadedCookedGSBackend(std::move(recorder));
            gs->Initialize(nullptr, 0u);
            uint32_t expected = 0;
            for (uint32_t i = 0; i < 5000u; ++i)
            {
                GSPrimitiveBatch prim{};
                prim.vertices[0].x = static_cast<float>(i);
                prim.vertexCount = 1;
                gs->Submit(prim);
                ++expected;
                if (i % 7u == 0u)
                {
                    std::vector<uint8_t> image(1u + i % 13u, static_cast<uint8_t>(i % 200u)); // never 0xEE
                    gs->UploadImage(image.data(), static_cast<uint32_t>(image.size()));
                    image.assign(image.size(), 0xEEu); // the queue keeps its own copy
                    ++expected;
                }
                if (i % 11u == 0u)
                {
                    GSTex0Reg tex0{};
                    tex0.cbp = i;
                    gs->LoadClut(tex0, GSTexClutReg{});
                    ++expected;
                }
                if (i % 97u == 0u)
                {
                    GSPresentationRequest request{};
                    request.field = i;
                    gs->VBlank(request);
                    ++expected;
                }
                if (i % 89u == 0u) // MKSM: patch 0119, a flip after the primitive i
                {
                    GSPresentationRequest request{};
                    request.dispfb1 = i;
                    gs->DisplayChanged(request);
                    ++expected;
                }
            }
            gs->WaitIdle(); // returns once every call before it has run
            t.Equals(static_cast<uint32_t>(record.events.size()), expected, "WaitIdle waits for every call queued before it");
            gs->WaitIdle(); // and returns at once when nothing is queued
            gs->WriteVram(0u, 0u, 1u, 0u, 0u, 1234u);
            ++expected;
            // a call that returns data waits for everything queued before it
            t.Equals(gs->ReadVram(0u, 0u, 1u, 0u, 0u), expected, "ReadVram runs after every call queued before it");
            t.IsTrue(gs->ClearFramebuffer(GSContext{}, 0u), "ClearFramebuffer returns the wrapped backend's answer");
            t.Equals(static_cast<uint32_t>(record.events.size()), expected, "every call reached the wrapped backend");
            bool ordered = true, copies = true, oneThread = true, flipsInPlace = true;
            uint32_t nextPrim = 0, flips = 0;
            const std::thread::id worker = record.initThread;
            for (const RecordingCookedBackend::Event &e : record.events)
            {
                oneThread = oneThread && e.thread == worker;
                if (e.op == 1)
                    ordered = ordered && e.value == nextPrim++;
                if (e.op == 2)
                    for (uint8_t b : e.data)
                        copies = copies && b != 0xEEu;
                if (e.op == 6)
                {
                    flipsInPlace = flipsInPlace && nextPrim == e.value + 1u; // right after its primitive, before the next
                    ++flips;
                }
            }
            t.IsTrue(flipsInPlace && flips == 57u, "a flip (DisplayChanged) arrives in order with the drawing");
            t.IsTrue(ordered, "the primitives arrive in the order submitted");
            t.IsTrue(copies, "an upload's data is the caller's at the call, not after");
            t.IsTrue(oneThread && worker != std::this_thread::get_id() && record.readThread == worker,
                     "the wrapped backend runs only on the worker thread");
            t.Equals(record.events.back().value, 1234u, "the last call queued runs last");
        });
    });
}
