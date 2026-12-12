#include "runtime/gs/gs_parallel_backend.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/gs_texture_hash.h"
#include "runtime/ps2_memory.h"
#include "ps2_log.h"
#include "context.hpp"
#include "device.hpp"
#include "gs_interface.hpp"
#include "thread_id.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <string>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <cstdio>
#include <chrono>
#include <filesystem>
#include <map>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

namespace
{
    // MKSM: MKSM_CRASH_TRACE=1 prints the faulting thread's stack, with symbols from the runner's PDB, when the process
    // crashes ([gs-crash] lines): AMD's Vulkan driver crashed (amdvlk64.dll, 0xC0000005) one to two minutes in.
    LONG WINAPI crashTrace(EXCEPTION_POINTERS *info)
    {
        HANDLE process = GetCurrentProcess();
        HANDLE thread = GetCurrentThread();
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        SymInitialize(process, nullptr, TRUE);
        CONTEXT context = *info->ContextRecord;
        std::fprintf(stderr, "[gs-crash] exception 0x%08lX at %p, thread %lu" "\n",
                     info->ExceptionRecord->ExceptionCode, info->ExceptionRecord->ExceptionAddress, GetCurrentThreadId());
        if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2)
            std::fprintf(stderr, "[gs-crash] %s address 0x%llX" "\n",
                         info->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
                         static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]));
        STACKFRAME64 frame{};
        frame.AddrPC.Offset = context.Rip;
        frame.AddrPC.Mode = AddrModeFlat;
        frame.AddrFrame.Offset = context.Rbp;
        frame.AddrFrame.Mode = AddrModeFlat;
        frame.AddrStack.Offset = context.Rsp;
        frame.AddrStack.Mode = AddrModeFlat;
        for (int depth = 0; depth < 48; ++depth)
        {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame, &context, nullptr, SymFunctionTableAccess64,
                             SymGetModuleBase64, nullptr) || frame.AddrPC.Offset == 0)
                break;
            const DWORD64 pc = frame.AddrPC.Offset;
            const DWORD64 base = SymGetModuleBase64(process, pc);
            char module[MAX_PATH] = "?";
            if (base)
                GetModuleFileNameA(reinterpret_cast<HMODULE>(base), module, MAX_PATH);
            const char *moduleName = std::strrchr(module, '\\') ? std::strrchr(module, '\\') + 1 : module;
            alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 512];
            auto *symbol = reinterpret_cast<SYMBOL_INFO *>(buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 511;
            DWORD64 displacement = 0;
            const bool named = SymFromAddr(process, pc, &displacement, symbol) != FALSE;
            std::fprintf(stderr, "[gs-crash] #%02d %s+0x%llX %s+0x%llX" "\n", depth, moduleName,
                         static_cast<unsigned long long>(pc - base), named ? symbol->Name : "?",
                         static_cast<unsigned long long>(displacement));
        }
        std::fflush(stderr);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void installCrashTrace()
    {
        const char *setting = std::getenv("MKSM_CRASH_TRACE");
        if (setting && std::atoi(setting) != 0)
        {
            SetUnhandledExceptionFilter(crashTrace);
            std::fprintf(stderr, "[gs-crash] crash trace installed (MKSM_CRASH_TRACE)" "\n");
        }
    }
}
#else
namespace
{
    void installCrashTrace() {}
}
#endif

namespace
{
    constexpr size_t VramSize = 4 * 1024 * 1024;
    uint64_t word(const void *data)
    {
        uint64_t value;
        std::memcpy(&value, data, 8);
        return value;
    }

    unsigned bitsPerPixel(unsigned psm)
    {
        switch (psm & 63)
        {
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return 24;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 16;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            return 8;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return 4;
        default:
            return 32;
        }
    }

    using Reader = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);
    using Writer = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    struct PixelAccess
    {
        Reader read;
        Writer write;
    };

    PixelAccess pixelAccess(unsigned psm)
    {
        using namespace GSMem;
        switch (psm & 63)
        {
#define PSM(id, name) \
    case GS_PSM_##id: \
        return {Read##name, Write##name}
            PSM(CT32, CT32);
            PSM(CT24, CT24);
            PSM(CT16, CT16);
            PSM(CT16S, CT16S);
            PSM(T8, P8);
            PSM(T8H, P8H);
            PSM(T4, P4);
            PSM(T4HL, P4HL);
            PSM(T4HH, P4HH);
            PSM(Z32, Z32);
            PSM(Z24, Z24);
            PSM(Z16, Z16);
            PSM(Z16S, Z16S);
#undef PSM
        default:
            return {ReadNull, WriteNull};
        }
    }

    // MKSM: the backend's own Vulkan device (Granite picks the GPU). Upstream shares the frames with the window's
    // OpenGL context (gs_gl_interop.cpp), which crashed AMD's OpenGL driver (atio6axx.dll) here; Present reads them
    // back to host memory instead, and the host shows them as it shows the CPU backend's.
    struct VulkanDevice
    {
        Vulkan::Context context;
        Vulkan::Device device;

        VulkanDevice()
        {
            if (!Vulkan::Context::init_loader(nullptr))
                throw std::runtime_error("parallel-gs: Vulkan loader unavailable");
            context.set_num_thread_indices(1);
            if (!context.init_instance_and_device(nullptr, 0, nullptr, 0))
                throw std::runtime_error("parallel-gs: Vulkan device initialization failed");
            device.set_context(context);
            device.init_frame_contexts(8); // paraLLEl-GS flushes often: two made each flush wait for the GPU
            device.next_frame_context();
        }
    };

    // MKSM: the picture's settings. A field-rendered game's fields (SMODE2 INT and FFMD) come raw and the frontend
    // weaves them (gs_field_blend.h), as on the CPU backend. PS2X_GS_SSAA (1, 2, 4, 8 or 16 samples, 1 by default)
    // super-samples the drawing. PS2X_GS_RESOLUTION=2 doubles the picture: the fields are drawn field-aware and
    // scanned out at twice their size (4 samples or more), each at the same place (a constant phase: paraLLEl-GS
    // moves a phase-0 field up a row, which shook whenever the phase was not the buffer's own, as on this game's late
    // frames), and the frontend weaves each field's own rows (GsFieldBlend::takeOwnRows): a woven picture twice as wide
    // and sharp, stable as the 1x one.
    struct PictureSettings
    {
        ParallelGS::SuperSampling samples = ParallelGS::SuperSampling::X1;
        bool highResolution = false; // PS2X_GS_RESOLUTION=2

        static ParallelGS::SuperSampling samplesOf(int count)
        {
            switch (count)
            {
            case 2: return ParallelGS::SuperSampling::X2;
            case 4: return ParallelGS::SuperSampling::X4;
            case 8: return ParallelGS::SuperSampling::X8;
            case 16: return ParallelGS::SuperSampling::X16;
            default: return ParallelGS::SuperSampling::X1;
            }
        }

        PictureSettings()
        {
            if (const char *ssaa = std::getenv("PS2X_GS_SSAA"))
                samples = samplesOf(std::atoi(ssaa));
            if (const char *resolution = std::getenv("PS2X_GS_RESOLUTION"))
                highResolution = std::atoi(resolution) >= 2;
            if (highResolution && int(samples) < int(ParallelGS::SuperSampling::X4))
                samples = ParallelGS::SuperSampling::X4; // the high-resolution scanout needs 4 samples or more
        }
    };

    // MKSM: diagnostic (PS2X_HD_PROBE=<folder of a PCSX2 replacement pack>): names every texture the game selects
    // (TEX0) as PCSX2 would (gs_texture_hash.h) and counts how many of them the pack has, to prove the hashing before
    // any texture is replaced. Reads GS memory back after each upload (slow). Tagged [mksm-hd].
    struct TextureProbe
    {
        bool enabled = false;
        std::unordered_set<std::string> names;     // the pack's names, without extension
        std::unordered_set<std::string> textures;  // their texture hash field
        std::vector<uint8_t> vram;
        bool vramDirty = true;
        uint64_t generation = 0;
        uint64_t clutSource = 0;                   // the last TEX0 that loaded a palette (CLD)
        struct Context
        {
            uint64_t tex1 = 0, mip1 = 0, mip2 = 0;
        };
        struct Selected
        {
            uint64_t tex0;
            uint32_t context;
            Context state;
        };
        std::array<Context, 2> contexts{};
        std::vector<Selected> pending;
        uint64_t mipFull = 0;
        std::map<std::pair<uint32_t, uint32_t>, uint64_t> mipVariants; // (first level, last level) -> matches
        std::unordered_map<uint32_t, uint32_t> namesPerTbp;
        std::map<uint32_t, uint64_t> unhandledFormats;                 // psm -> selections not handled            // tbp0 | psm << 16 -> distinct missed names
        std::unordered_set<uint64_t> seenKeys;
        std::unordered_set<std::string> seenNames;
        uint64_t full = 0, textureOnly = 0, none = 0, unhandled = 0, unhandledPalette = 0;
        std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();

        void open()
        {
            const char *folder = std::getenv("PS2X_HD_PROBE");
            if (!folder || !*folder)
                return;
            std::error_code ec;
            for (auto it = std::filesystem::recursive_directory_iterator(folder, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            {
                if (!it->is_regular_file())
                    continue;
                const std::string stem = it->path().stem().string();
                names.insert(stem);
                textures.insert(stem.substr(0, stem.find('-')));
            }
            enabled = true;
            std::printf("[mksm-hd] probe: %zu names in %s\n", names.size(), folder);
        }

        void tex0(uint64_t value, uint32_t c)
        {
            if ((value >> 61) & 7) // CLD: this TEX0 loads the palette
                clutSource = value;
            Context &ctx = contexts[c];
            // GSState::GIFRegHandlerTEX0: with TEX1.MTBA a TEX0 write sets MIPTBP1 from the texture's width
            const uint32_t tw = std::min<uint32_t>(uint32_t(value >> 26) & 15, 15), psm = uint32_t(value >> 20) & 63;
            const uint32_t psmBits = psm == 0x13 || psm == 0x1b ? 8 : psm == 0x14 || psm == 0x24 || psm == 0x2c ? 4
                                     : (psm == 0x02 || psm == 0x0a || psm == 0x32 || psm == 0x3a) ? 16 : 32;
            const uint32_t maxTex = psmBits < 32 ? 10 : 9;
            if (((ctx.tex1 >> 9) & 1) && tw >= 5 && tw <= maxTex && (psm & 0x30) != 0x30)
            {
                uint32_t bp = uint32_t(value & 0x3fff), bw = std::max(1u, (1u << tw) >> 6);
                uint32_t size = ((1u << tw) * (1u << tw) * (psmBits >> 2)) >> 9;
                uint64_t mip1 = 0;
                for (uint32_t k = 0; k < 3; ++k)
                {
                    bp += size;
                    bw = std::max<uint32_t>(bw >> 1, 1);
                    size = std::max<uint32_t>(size >> 2, 1);
                    mip1 |= (uint64_t(bp & 0x3fff) | (uint64_t(bw & 0x3f) << 14)) << (20 * k);
                }
                ctx.mip1 = mip1;
            }
            pending.push_back({value, c, ctx});
        }

        // TEX1, MIPTBP1, MIPTBP2 of a context: also given to the TEX0 just selected in that context (the game may write
        // them after TEX0, before the draw)
        void reg(uint8_t addr, uint64_t value)
        {
            const uint32_t c = addr & 1;
            Context &ctx = contexts[c];
            uint64_t Context::*field = addr <= 0x15 ? &Context::tex1 : addr <= 0x35 ? &Context::mip1 : &Context::mip2;
            ctx.*field = value;
            for (auto it = pending.rbegin(); it != pending.rend(); ++it)
                if (it->context == c)
                {
                    it->state.*field = value;
                    break;
                }
        }

        template <typename Gs>
        void process(Gs &gs)
        {
            if (pending.empty())
                return;
            for (const Selected &selected : pending)
            {
                using namespace GSTextureHash;
                const uint64_t value = selected.tex0;
                const Tex0 t = Tex0::decode(value);
                const Tex0 clut = Tex0::decode(((value >> 61) & 7) ? value : clutSource);
                if (vramDirty)
                {
                    const auto *mapped = static_cast<const uint8_t *>(gs.map_vram_read(0, kVramSize));
                    vram.assign(mapped, mapped + kVramSize);
                    vramDirty = false;
                    ++generation;
                }
                const uint64_t tex1 = selected.state.tex1;
                const uint32_t mxl = std::min<uint32_t>(uint32_t(tex1 >> 2) & 7, 6), mmin = uint32_t(tex1 >> 6) & 7;
                const bool mipmapped = mxl > 0 && mmin >= 2 && mmin <= 5;
                const uint64_t keyParts[6] = {value & ~(7ull << 61), isPalette(t.psm) ? clutSource & 0x00FFFFE000000000ull : 0,
                                              generation, mipmapped ? tex1 & 0x1c : 0, mipmapped ? selected.state.mip1 : 0,
                                              mipmapped ? selected.state.mip2 : 0};
                if (!seenKeys.insert(XXH3_64bits(keyParts, sizeof keyParts)).second)
                    continue;
                if (!handled(t.psm))
                {
                    ++unhandled;
                    ++unhandledFormats[t.psm];
                    continue;
                }
                uint64_t clutHash = 0;
                if (isPalette(t.psm))
                {
                    std::vector<uint32_t> entries;
                    if (!palette(vram.data(), clut, t, entries))
                    {
                        ++unhandledPalette;
                        continue;
                    }
                    clutHash = paletteHash(entries);
                }
                const uint64_t textureHashValue = textureHash(vram.data(), t);
                const std::string n = name(textureHashValue, clutHash, bits(t), isPalette(t.psm));
                if (!seenNames.insert(n).second)
                    continue;
                char textureField[24];
                std::snprintf(textureField, sizeof textureField, "%llx", (unsigned long long)textureHashValue);
                bool mipMatch = false;
                if (!names.count(n) && mipmapped)
                {
                    // PCSX2 names a mipmapped draw's texture from its first level used (lod.x, its TEX0) and, with its
                    // hardware mipmapping, hashes the levels from there to MXL (HashCacheKey::Create)
                    Tex0 levels[7];
                    for (uint32_t i = 0; i <= mxl; ++i)
                        levels[i] = mipLevelTex0(t, selected.state.mip1, selected.state.mip2, i);
                    for (uint32_t first = 0; first <= mxl && !mipMatch; ++first)
                        for (uint32_t last : {mxl, first})
                        {
                            if (!handled(levels[first].psm))
                                break;
                            const uint64_t h = textureHashMips(vram.data(), levels + first, last - first + 1, Texa(), Region());
                            const std::string m = name(h, clutHash, bits(levels[first]), isPalette(t.psm));
                            if (names.count(m))
                            {
                                mipMatch = true;
                                ++mipVariants[{first, last}];
                                if (++mipFull <= 20)
                                    std::printf("[mksm-hd] mip match %s (levels %u-%u of %u, tbp %u)\n", m.c_str(), first,
                                                last, mxl, levels[first].tbp0);
                                break;
                            }
                        }
                }
                if (mipMatch)
                    continue;
                if (names.count(n))
                {
                    if (++full <= 20 || isPalette(t.psm))
                        std::printf("[mksm-hd] match %s (tbp %u tbw %u psm %02x)\n", n.c_str(), t.tbp0, t.tbw, t.psm);
                }
                else if (textures.count(textureField))
                {
                    if (++textureOnly <= 20)
                        std::printf("[mksm-hd] texture only %s (cbp %u cpsm %u csm %u csa %u)\n", n.c_str(), clut.cbp,
                                    clut.cpsm, clut.csm, t.csa);
                }
                else
                {
                    ++namesPerTbp[t.tbp0 | (t.psm << 16)];
                    if (++none <= 10 || isPalette(t.psm))
                        std::printf("[mksm-hd] no match %s (tbp %u tbw %u psm %02x %ux%u, tex1 %llx mip1 %llx)\n", n.c_str(),
                                    t.tbp0, t.tbw, t.psm, 1u << t.tw, 1u << t.th, (unsigned long long)tex1,
                                    (unsigned long long)selected.state.mip1);
                }
            }
            pending.clear();
            const auto now = std::chrono::steady_clock::now();
            if (now - lastReport >= std::chrono::seconds(10))
            {
                lastReport = now;
                std::printf("[mksm-hd] names %zu: full %llu, texture only %llu, none %llu; not handled %llu textures, "
                            "%llu palettes; mip matches %llu\n", seenNames.size(), (unsigned long long)full,
                            (unsigned long long)textureOnly, (unsigned long long)none, (unsigned long long)unhandled,
                            (unsigned long long)unhandledPalette, (unsigned long long)mipFull);
                for (const auto &f : unhandledFormats)
                    std::printf("[mksm-hd]   not handled psm %02x: %llu\n", f.first, (unsigned long long)f.second);
                for (const auto &v : mipVariants)
                    std::printf("[mksm-hd]   mip levels %u-%u: %llu\n", v.first.first, v.first.second,
                                (unsigned long long)v.second);
                std::vector<std::pair<uint32_t, uint32_t>> top(namesPerTbp.begin(), namesPerTbp.end());
                std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                for (size_t i = 0; i < top.size() && i < 6; ++i)
                    std::printf("[mksm-hd]   missed names at tbp %u psm %02x: %u\n", top[i].first & 0xffff,
                                top[i].first >> 16, top[i].second);
                std::fflush(stdout);
            }
        }
    };

    class ParallelBackend final : public GSRasterBackend, private ParallelGS::SignalInterface
    {
        // All GSInterface/Device entry points are serialized, including presentation.
        mutable std::recursive_mutex mutex;
        VulkanDevice vulkan; // MKSM: instead of GSGLInterop
        PictureSettings settings; // MKSM
        mutable ParallelGS::GSInterface gs;
        // MKSM: the pictures scanned out at the last vertical blanks, in host-visible memory (VBlank, Present).
        struct Picture
        {
            Vulkan::BufferHandle buffer;
            VkDeviceSize capacity = 0;
            Vulkan::Fence fence;
            uint32_t width = 0, height = 0;
            uint64_t sequence = 0;
            bool deinterlaced = false;
            bool ownRowsOnly = false; // MKSM: a field-aware 2x field: the frontend gets its even rows (takeOwnRows)
            uint32_t parity = 0;
            uint64_t displayBuffer = 0; // the display buffer (DISPFB) it showed
        };
        std::array<Picture, 3> pictures;
        int latest = -1, next = 0;
        uint64_t scanouts = 0;
        GSRegisters &priv;
        struct Lock
        {
            std::lock_guard<std::recursive_mutex> guard;
            explicit Lock(std::recursive_mutex &m) : guard(m) { Util::register_thread_index(0); }
        };
        uint64_t bitblt = 0, trxreg = 0;
        GSTransferSnapshot transfer;
        size_t transferBytes = 0, uploadedBytes = 0;
        std::array<uint8_t, 8> uploadTail{};
        size_t uploadTailSize = 0;
        std::array<uint8_t, 16> fifoTail{};
        size_t fifoOffset = 16;
        mutable uint64_t readbacks = 0;
        TextureProbe probe; // MKSM: diagnostic (PS2X_HD_PROBE)

        void observeRegister(uint8_t addr, uint64_t value)
        {
            if (addr == GS_REG_BITBLTBUF)
                bitblt = value;
            if (addr == GS_REG_TRXREG)
                trxreg = value;
            if (addr == GS_REG_TRXDIR)
            {
                transfer = {};
                transfer.direction = value & 3;
                transfer.totalPixels = uint32_t(trxreg & 0xfff) * uint32_t((trxreg >> 32) & 0xfff);
                unsigned psm = unsigned(bitblt >> (transfer.direction == 1 ? 24 : 56)) & 63;
                transferBytes = (size_t(transfer.totalPixels) * bitsPerPixel(psm) + 7) / 8;
                transfer.localToHostPendingBytes = transfer.direction == 1 ? transferBytes : 0;
                if (transfer.direction == 1 && transferBytes)
                    ++readbacks;
                transfer.copiedPixels = transfer.direction == 2 ? transfer.totalPixels : 0;
                uploadedBytes = uploadTailSize = 0;
                fifoOffset = fifoTail.size();
            }

            if (addr == GS_REG_HWREG)
                observeImage(8);
            if (probe.enabled)
            {
                if (addr == 0x06 || addr == 0x07) // TEX0_1, TEX0_2
                    probe.tex0(value, addr & 1);
                if (addr == 0x14 || addr == 0x15 || (addr >= 0x34 && addr <= 0x37)) // TEX1, MIPTBP1, MIPTBP2
                    probe.reg(addr, value);
                if (addr == GS_REG_TRXDIR)
                    probe.vramDirty = true;
            }
        }
        void observeImage(size_t bytes)
        {
            if (transfer.direction != 0)
                return;
            probe.vramDirty = true;
            uploadedBytes = std::min(transferBytes, uploadedBytes + bytes);
            transfer.copiedPixels = std::min<size_t>(transfer.totalPixels, uploadedBytes * 8 / bitsPerPixel(unsigned(bitblt >> 56)));
            auto width = uint32_t(trxreg & 0xfff);
            if (width)
            {
                transfer.x = transfer.copiedPixels % width;
                transfer.y = transfer.copiedPixels / width;
            }
        }

        // Observe transfer boundaries only; the upstream decoder alone executes commands.
        // Start from upstream's saved PATH state, including packets split across DMA calls.
        void observeGIF(uint32_t path, const uint8_t *data, size_t size)
        {
            auto state = gs.get_gif_path(path);
            for (size_t offset = 0; offset < size;)
            {
                if (state.loop == state.tag.NLOOP)
                {
                    std::memcpy(&state.tag, data + offset, 16);
                    state.reg = state.loop = 0;
                    offset += 16;
                    continue;
                }
                unsigned nreg = state.tag.NREG ? state.tag.NREG : 16;
                if (state.tag.FLG >= 2)
                {
                    size_t count = std::min<size_t>(state.tag.NLOOP - state.loop, (size - offset) / 16);
                    observeImage(count * 16);
                    state.loop += uint32_t(count);
                    offset += count * 16;
                }
                else
                {
                    // Only packed A+D can address the transfer registers (>= 0x50).
                    const uint64_t descriptors = word(reinterpret_cast<const uint8_t *>(&state.tag) + 8);
                    if (state.tag.FLG == 0 && ((descriptors >> (state.reg * 4)) & 15) == 14)
                        observeRegister(uint8_t(word(data + offset + 8) & 127), word(data + offset));
                    unsigned count = state.tag.FLG == 0 ? 1 : 2;
                    for (unsigned half = 0; probe.enabled && half < count; ++half)
                    {
                        // MKSM: TEX0 given by a PACKED or REGLIST descriptor (diagnostic, PS2X_HD_PROBE)
                        const unsigned r = (state.reg + half) % nreg;
                        const unsigned desc = unsigned(descriptors >> (r * 4)) & 15;
                        if ((desc == 6 || desc == 7) && (state.tag.FLG == 1 || half == 0))
                            probe.tex0(word(data + offset + half * 8), desc & 1);
                    }
                    while (count-- && state.loop < state.tag.NLOOP)
                        if (++state.reg == nreg)
                        {
                            state.reg = 0;
                            ++state.loop;
                        }
                    offset += 16;
                }
            }
        }

        bool on_signal(uint64_t value) override
        {
            auto mask = uint32_t(value >> 32);
            auto id = (uint32_t(priv.siglblid) & ~mask) | (uint32_t(value) & mask);
            priv.siglblid = (priv.siglblid & 0xffffffff00000000ull) | id;
            priv.csr.fetch_or(1);
            return false;
        }

        bool on_finish(uint64_t) override
        {
            // MKSM: no flush() and wait_idle() here (upstream): returning true asks for a flush, and the readbacks wait
            // for the GPU themselves. The drain ran on the game thread at every FINISH.
            priv.csr.fetch_or(2);
            return true;
        }

        bool on_label(uint64_t value) override
        {
            auto mask = uint32_t(value >> 32);
            auto id = (uint32_t(priv.siglblid >> 32) & ~mask) | (uint32_t(value) & mask);
            priv.siglblid = (uint64_t(id) << 32) | uint32_t(priv.siglblid);
            return false;
        }

    public:
        // MKSM: a settings menu changes the picture while the game runs (GSOptions::dynamic_super_sampling); the
        // resolution is read at each vertical blank, and 2x needs 4 samples or more
        void SetPictureSettings(uint32_t samples, bool highResolution) override
        {
            std::lock_guard<std::recursive_mutex> lock(mutex);
            const ParallelGS::SuperSampling rate =
                PictureSettings::samplesOf(highResolution ? std::max(int(samples), 4) : int(samples));
            if (rate != settings.samples)
            {
                gs.set_super_sampling_rate(rate, true, false); // as GSOptions' defaults: ordered grid, no textures
                settings.samples = rate;
            }
            settings.highResolution = highResolution;
        }

        explicit ParallelBackend(GSRegisters &registers) : priv(registers)
        {
            installCrashTrace(); // MKSM: diagnostic (MKSM_CRASH_TRACE)
            ParallelGS::GSOptions options{}; // MKSM: super-sampling (PictureSettings)
            options.super_sampling = settings.samples;
            // MKSM: the rate can change while the game runs (SetPictureSettings); paraLLEl-GS then sizes its sample
            // memory for the largest rate the GPU supports (with 16 samples, 18 copies of the 4 MB of GS memory, twice)
            options.dynamic_super_sampling = true;
            if (!gs.init(&vulkan.device, options))
                throw std::runtime_error("parallel-gs: GS initialization failed; check Vulkan feature diagnostics above");
            // MKSM: no sampler feedback (texture analysis, new in paraLLEl-GS 3a66c19): AMD's Vulkan driver
            // (amdvlk64.dll 32.0.21045.20006) crashed compiling its compute pipeline (a null read in
            // vkCreateComputePipelines, from GSRenderer::dispatch_texture_analysis), one to two minutes in.
            ParallelGS::DebugMode debug{};
            debug.disable_sampler_feedback = true;
            gs.set_debug_mode(debug);
            gs.set_signal_interface(this);
            probe.open();
        }

        ~ParallelBackend() override
        {
            Lock lock(mutex);
            gs.flush();
            vulkan.device.wait_idle();
        }

        bool UsesRawCommands() const override
        {
            return true;
        }

        uint64_t GetReadbackCount() const override
        {
            Lock lock(mutex);
            return readbacks;
        }

        void Initialize(uint8_t *vram, uint32_t size) override
        {
            Lock lock(mutex);
            if (!vram || size < VramSize)
                throw std::invalid_argument("parallel-gs requires 4 MiB initial VRAM");
            std::memcpy(gs.map_vram_write(0, VramSize), vram, VramSize);
            gs.end_vram_write(0, VramSize);
        }

        void Reset() override
        {
            Lock lock(mutex);
            gs.flush();
            vulkan.device.wait_idle();
            gs.reset_context_state();
            bitblt = trxreg = transferBytes = uploadedBytes = uploadTailSize = 0;
            fifoOffset = 16;
            transfer = {};
        }

        void ProcessGIF(uint32_t path, const uint8_t *data, uint32_t size) override
        {
            Lock lock(mutex);
            if (path < 1 || path > 3 || size % 16)
                throw std::invalid_argument("parallel-gs: invalid GIF path or size");
            if (!data || !size)
                return;
            observeGIF(path, data, size);
            gs.gif_transfer(path, data, size);
            if (probe.enabled)
                probe.process(gs);
        }

        void WriteRegisterRaw(uint8_t addr, uint64_t value) override
        {
            Lock lock(mutex);
            if (addr >= 128)
                return; // Reserved addresses never index upstream's 128-entry table.
            observeRegister(addr, value);
            // Compatibility aliases used by native stubs, not actual GIF registers.
            switch (addr)
            {
            case 0x59:
                priv.dispfb1 = value; // MKSM: upstream counts flips here (writeDisplayFramebuffer); see ps2_frame_counter.h
                return;
            case 0x5a:
                priv.display1 = value;
                return;
            case 0x5b:
                priv.dispfb2 = value; // MKSM: as above
                return;
            case 0x5c:
                priv.display2 = value;
                return;
            case 0x5f:
                priv.bgcolor = value;
                return;
            }
            gs.write_register(static_cast<ParallelGS::RegisterAddr>(addr), value);
            if (probe.enabled)
                probe.process(gs);
        }

        void Submit(const GSPrimitiveBatch &) override
        {
            throw std::logic_error("parallel-gs received a CPU primitive batch");
        }

        void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override
        {
        }

        void BeginTransfer(const GSTransferCommand &) override
        {
            throw std::logic_error("parallel-gs requires raw transfer registers");
        }

        void UploadImage(const uint8_t *data, uint32_t size) override
        {
            Lock lock(mutex);
            if (!data || transfer.direction != 0)
                return;
            size = uint32_t(std::min<size_t>(size, transferBytes - uploadedBytes));
            observeImage(size);
            while (size)
            {
                auto n = std::min<size_t>(size, 8 - uploadTailSize);
                std::memcpy(uploadTail.data() + uploadTailSize, data, n);
                uploadTailSize += n;
                data += n;
                size -= uint32_t(n);
                if (uploadTailSize == 8 || uploadedBytes == transferBytes && size == 0)
                {
                    std::fill(uploadTail.begin() + uploadTailSize, uploadTail.end(), 0);
                    gs.write_register(ParallelGS::RegisterAddr::HWREG, word(uploadTail.data()));
                    uploadTailSize = 0;
                }
            }
        }

        void Flush() override
        {
            Lock lock(mutex);
            gs.flush();
        }

        void TextureFlush() override
        {
            WriteRegisterRaw(GS_REG_TEXFLUSH, 0);
        }

        void Sync(GSSyncReason reason) override
        {
            Lock lock(mutex);
            if (reason == GSSyncReason::Reset) // MKSM: not on FINISH (see on_finish)
            {
                gs.flush();
                vulkan.device.wait_idle();
            }
            // map_vram_read and the upstream FIFO synchronize their own readbacks.
        }

        // MKSM: one vsync() per field on the EE thread (GS::vblank), its picture copied to one of three host-visible
        // buffers. paraLLEl-GS's deinterlacer needs every field in order; upstream called vsync() from the host loop,
        // which skips and repeats fields.
        void VBlank(const GSPresentationRequest &request) override
        {
            Lock lock(mutex);
            gs.flush();
            // MKSM: a whole frame shown in interlaced frame mode (FFMD) whose field would be taller than the video
            // mode's (the PAL disc's 512x448 splash and loading screens in the game's NTSC mode: DISPLAY DH 895, libgraph's
            // 2h - 1 for h = 448) is scanned out as the full frame it is, progressive: field mode, half the raster
            // lines. The CRTC showed its top half, stretched and cut at the bottom.
            uint64_t smode2 = request.smode2;
            uint64_t display1 = request.display1;
            uint64_t display2 = request.display2;
            const uint32_t modeFieldLines = ((request.smode1 >> 13) & 3u) == 3u ? 288u : 240u;
            const uint64_t shown = (request.pmode & 2u) != 0u ? request.display2 : request.display1;
            const bool tallFrame = (smode2 & 3u) == 3u && (((shown >> 44) & 0x7FFu) + 1u) / 2u > modeFieldLines;
            if (tallFrame)
            {
                const auto halve = [](uint64_t display)
                {
                    const uint64_t dh = (display >> 44) & 0x7FFu;
                    return (display & ~(0x7FFull << 44)) | ((((dh + 1u) / 2u) - 1u) << 44);
                };
                smode2 &= ~2ull;
                display1 = halve(display1);
                display2 = halve(display2);
            }
            auto &p = gs.get_priv_register_state();
            p.qwords_lo[0] = request.pmode;
            p.qwords_lo[2] = request.smode1;
            p.qwords_lo[4] = smode2;
            p.qwords_lo[12] = request.syncv;
            p.qwords_lo[14] = request.dispfb1;
            p.qwords_lo[16] = display1;
            p.qwords_lo[18] = request.dispfb2;
            p.qwords_lo[20] = display2;
            p.qwords_lo[28] = request.bgcolor;
            ParallelGS::VSyncInfo info{};
            const bool fieldRendered = !tallFrame && (request.smode2 & 3u) == 3u;
            const bool highResolution = settings.highResolution && !tallFrame;
            // MKSM: at 2x every field is scanned out at the same place (see PictureSettings); the weave places them
            info.phase = highResolution && fieldRendered ? 1u : request.field;
            // MKSM: the library's own layout, which every scanout path ends in (upstream asked for TRANSFER_SRC, which
            // the interlaced and high-resolution paths leave in READ_ONLY_OPTIMAL); the copy below moves it on.
            info.dst_layout = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
            info.dst_stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            info.dst_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            // MKSM: off: libgraph's PAL origin (DX 656) against paraLLEl-GS's (169 x 4) moved the picture 5 pixels left.
            info.crtc_offsets = false;
            // MKSM: the raw fields of interlaced frame mode for the frontend's weave, at 1x and at 2x (PictureSettings),
            // and paraLLEl-GS's own deinterlacer for the other interlaced modes.
            info.force_progressive = highResolution || tallFrame;
            info.high_resolution_scanout = highResolution;
            info.anti_blur = highResolution;
            info.skip_deinterlace = !tallFrame && (fieldRendered || !request.deinterlace);
            const auto scanout = gs.vsync(info);
            if (!scanout.image)
            {
                latest = -1; // nothing on screen (display off, no read circuit)
                return;
            }
            if (scanout.image->get_format() != VK_FORMAT_R8G8B8A8_UNORM)
                throw std::runtime_error("parallel-gs: unexpected scanout format");

            Picture &slot = pictures[next];
            if (slot.fence)
            {
                slot.fence->wait(); // three fields ago: done long since
                slot.fence.reset();
            }
            slot.width = scanout.image->get_width();
            slot.height = scanout.image->get_height();
            const VkDeviceSize bytes = VkDeviceSize(slot.width) * slot.height * 4u;
            if (!slot.buffer || slot.capacity < bytes)
            {
                Vulkan::BufferCreateInfo buffer{};
                buffer.domain = Vulkan::BufferDomain::CachedHost;
                buffer.size = bytes;
                buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                slot.buffer = vulkan.device.create_buffer(buffer);
                slot.capacity = slot.buffer ? bytes : 0;
                if (!slot.buffer)
                    throw std::runtime_error("parallel-gs: readback buffer allocation failed");
            }
            auto cmd = vulkan.device.request_command_buffer();
            cmd->image_barrier(*scanout.image, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, // whatever pass wrote it last
                               VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            cmd->copy_image_to_buffer(*slot.buffer, *scanout.image, 0, {0, 0, 0}, {slot.width, slot.height, 1}, 0, 0,
                                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1});
            cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
            vulkan.device.submit(cmd, &slot.fence);
            slot.sequence = ++scanouts;
            slot.deinterlaced = !info.skip_deinterlace;
            // paraLLEl-GS may refuse the 2x scanout (its result says): then the field is a 1x one
            slot.ownRowsOnly = fieldRendered && info.skip_deinterlace && scanout.high_resolution_scanout;
            slot.parity = request.field;
            slot.displayBuffer = (request.pmode & 2u) != 0u ? request.dispfb2 : request.dispfb1;
            latest = next;
            next = (next + 1) % int(pictures.size());
        }

        // MKSM: the host thread's copy of the last picture scanned out (VBlank), presented like the CPU backend's.
        PresentationFrame Present(const GSPresentationRequest &) override
        {
            Vulkan::Fence fence;
            Vulkan::Fence previousFence;
            int index = -1;
            int previousIndex = -1;
            uint64_t sequence = 0;
            {
                Lock lock(mutex);
                if (latest < 0)
                    return {};
                index = latest;
                fence = pictures[index].fence;
                sequence = pictures[index].sequence;
                // MKSM: the field just before it, for the frontend's weave
                const int before = (index + int(pictures.size()) - 1) % int(pictures.size());
                if (pictures[before].sequence + 1u == sequence && pictures[before].buffer &&
                    pictures[before].width == pictures[index].width && pictures[before].height == pictures[index].height)
                {
                    previousIndex = before;
                    previousFence = pictures[before].fence;
                }
            }
            if (previousFence)
                previousFence->wait();
            if (fence)
                fence->wait(); // without the lock: the game thread goes on meanwhile
            PresentationFrame frame;
            {
                Lock lock(mutex);
                fence.reset();
                previousFence.reset();
                const Picture &slot = pictures[index];
                if (slot.sequence != sequence || !slot.buffer) // reused meanwhile (the host fell three fields behind)
                    return {};
                const auto *mapped = static_cast<const uint8_t *>(
                    vulkan.device.map_host_buffer(*slot.buffer, Vulkan::MEMORY_ACCESS_READ_BIT));
                if (!mapped)
                    return {};
                uint32_t height = slot.height;
                if (slot.ownRowsOnly)
                    GsFieldBlend::takeOwnRows(frame.pixels, mapped, slot.width, height);
                else
                    frame.pixels.assign(mapped, mapped + size_t(slot.width) * slot.height * 4u);
                vulkan.device.unmap_host_buffer(*slot.buffer, Vulkan::MEMORY_ACCESS_READ_BIT);
                frame.width = slot.width;
                frame.height = height;
                frame.deinterlaced = slot.deinterlaced;
                frame.fieldSequence = slot.sequence;
                frame.fieldParity = slot.parity;
                frame.fieldBuffer = slot.displayBuffer;
                if (previousIndex >= 0 && pictures[previousIndex].sequence + 1u == sequence)
                {
                    const Picture &before = pictures[previousIndex];
                    const auto *previous = static_cast<const uint8_t *>(
                        vulkan.device.map_host_buffer(*before.buffer, Vulkan::MEMORY_ACCESS_READ_BIT));
                    if (previous)
                    {
                        uint32_t previousHeight = before.height;
                        if (before.ownRowsOnly)
                            GsFieldBlend::takeOwnRows(frame.previousPixels, previous, before.width, previousHeight);
                        else
                            frame.previousPixels.assign(previous, previous + size_t(before.width) * before.height * 4u);
                        vulkan.device.unmap_host_buffer(*before.buffer, Vulkan::MEMORY_ACCESS_READ_BIT);
                        frame.previousParity = before.parity;
                        frame.previousBuffer = before.displayBuffer;
                    }
                }
            }
            for (size_t i = 3; i < frame.previousPixels.size(); i += 4)
                frame.previousPixels[i] = 0xFF;
            for (size_t i = 3; i < frame.pixels.size(); i += 4)
                frame.pixels[i] = 0xFF; // opaque, as the CPU backend presents
            return frame;
        }

        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            Lock lock(mutex);
            auto *mapped = const_cast<uint8_t *>(static_cast<const uint8_t *>(gs.map_vram_read(0, VramSize)));
            ++readbacks;
            return pixelAccess(psm).read(mapped, base, bw, x, y);
        }

        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            Lock lock(mutex);
            gs.map_vram_read(0, VramSize); // Preserve untouched pixels and packed-format lanes.
            auto *mapped = static_cast<uint8_t *>(gs.map_vram_write(0, VramSize));
            ++readbacks;
            pixelAccess(psm).write(mapped, base, bw, x, y, value);
            gs.end_vram_write(0, VramSize);
        }

        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            Lock lock(mutex);
            auto *mapped = static_cast<const uint8_t *>(gs.map_vram_read(0, VramSize));
            ++readbacks;
            out.assign(mapped, mapped + VramSize);
        }

        bool ClearFramebuffer(const GSContext &ctx, uint32_t rgba) override
        {
            Lock lock(mutex);
            if (!ctx.frame.fbw || (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24 &&
                                   ctx.frame.psm != GS_PSM_CT16 && ctx.frame.psm != GS_PSM_CT16S))
                return false;

            gs.map_vram_read(0, VramSize); // FBMSK and untouched VRAM require current contents.
            auto *mapped = static_cast<uint8_t *>(gs.map_vram_write(0, VramSize));
            ++readbacks;
            auto access = pixelAccess(ctx.frame.psm);

            if (ctx.fba & 1)
                rgba |= 0x80000000u;
            if (bitsPerPixel(ctx.frame.psm) == 16)
                rgba = ((rgba >> 3) & 31) | ((rgba >> 6) & 0x3e0) | ((rgba >> 9) & 0x7c00) | ((rgba >> 16) & 0x8000);

            for (uint32_t y = ctx.scissor.y0; y <= ctx.scissor.y1; ++y)
                for (uint32_t x = ctx.scissor.x0; x <= ctx.scissor.x1; ++x)
                {
                    auto old = access.read(mapped, ctx.frame.fbp * 32, ctx.frame.fbw, x, y);
                    access.write(mapped, ctx.frame.fbp * 32, ctx.frame.fbw, x, y,
                                 (rgba & ~ctx.frame.fbmsk) | (old & ctx.frame.fbmsk));
                }
            gs.end_vram_write(0, VramSize);
            return true;
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            Lock lock(mutex);
            if (!dst)
                return 0;
            auto count = uint32_t(std::min<size_t>(maxBytes, transfer.localToHostPendingBytes));
            for (uint32_t i = 0; i < count; ++i)
            {
                if (fifoOffset == 16)
                {
                    gs.read_transfer_fifo(fifoTail.data(), 1);
                    fifoOffset = 0;
                }
                dst[i] = fifoTail[fifoOffset++];
            }
            transfer.localToHostPendingBytes -= count;
            return count;
        }

        GSTransferSnapshot GetTransferSnapshot() const override
        {
            Lock lock(mutex);
            return transfer;
        }

        void ReadRegisterState(GSDebugSnapshot &s) const override
        {
            Lock lock(mutex);
            const auto &r = gs.get_register_state();
            for (unsigned i = 0; i < 2; ++i)
            {
                auto &c = s.ctx[i];
                const auto &v = r.ctx[i];
                auto f = v.frame.bits, t = v.tex0.bits, sc = v.scissor.bits, z = v.zbuf.bits;
                c.frame = {uint32_t(f & 511), uint32_t((f >> 16) & 63), uint8_t((f >> 24) & 63), uint32_t(f >> 32)};
                c.zbuf = {uint32_t(z & 511), uint8_t(((z >> 24) & 15) | 0x30), bool((z >> 32) & 1)};
                c.scissor = {uint16_t(sc & 2047), uint16_t((sc >> 16) & 2047), uint16_t((sc >> 32) & 2047), uint16_t((sc >> 48) & 2047)};
                c.xyoffset = {uint16_t(v.xyoffset.bits), uint16_t(v.xyoffset.bits >> 32)};
                c.tex0 = {uint32_t(t & 16383), uint8_t((t >> 14) & 63), uint8_t((t >> 20) & 63), uint8_t((t >> 26) & 15),
                          uint8_t((t >> 30) & 15), uint8_t((t >> 34) & 1), uint8_t((t >> 35) & 3), uint32_t((t >> 37) & 16383),
                          uint8_t((t >> 51) & 15), uint8_t((t >> 55) & 1), uint8_t((t >> 56) & 31), uint8_t(t >> 61)};
                c.tex1 = v.tex1.bits;
                c.miptbp1 = v.miptbl_1_3.bits;
                c.miptbp2 = v.miptbl_4_6.bits;
                c.clamp = v.clamp.bits;
                c.alpha = v.alpha.bits;
                c.test = v.test.bits;
                c.fba = v.fba.bits;
            }

            auto p = r.prim.bits;
            s.prim = {GSPrimType(p & 7), bool(p & 8), bool(p & 16), bool(p & 32), bool(p & 64), bool(p & 128), bool(p & 256), bool(p & 512), bool(p & 1024)};
            auto b = r.bitbltbuf.bits, t = r.trxpos.bits, a = r.texa.bits, c = r.texclut.bits;
            s.texa = {uint8_t(a), bool(a & 0x8000), uint8_t(a >> 32)};
            s.texclut = {uint8_t(c & 63), uint8_t((c >> 6) & 63), uint16_t((c >> 12) & 1023)};
            s.scanmsk = r.scanmsk.bits;
            s.dimx = r.dimx.bits;
            s.dthe = r.dthe.bits;
            s.colclamp = r.colclamp.bits;
            s.bitbltbuf = {uint32_t(b & 16383), uint8_t((b >> 16) & 63), uint8_t((b >> 24) & 63),
                           uint32_t((b >> 32) & 16383), uint8_t((b >> 48) & 63), uint8_t((b >> 56) & 63)};

            s.trxpos = {uint16_t(t & 2047), uint16_t((t >> 16) & 2047), uint16_t((t >> 32) & 2047), uint16_t((t >> 48) & 2047), uint8_t((t >> 59) & 3)};
            s.trxreg = {uint16_t(r.trxreg.bits & 4095), uint16_t((r.trxreg.bits >> 32) & 4095)};
            s.trxdir = uint32_t(r.trxdir.bits & 3);
        }
    };
}

std::unique_ptr<GSRasterBackend> CreateParallelGSBackend(GSRegisters &registers)
{
    // MKSM: upstream's RUNTIME_WARNING (ps2_log.h on its branch) is not in the pinned tree.
    std::cerr << "GS Parallel backend is experimental and may not be fully compatible with all games." << std::endl;
    return std::make_unique<ParallelBackend>(registers);
}
