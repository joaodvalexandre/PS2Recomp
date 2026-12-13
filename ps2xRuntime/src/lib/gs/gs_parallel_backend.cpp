#include "runtime/gs/gs_parallel_backend.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/gs_texture_cache.h"
#include "runtime/gs/gs_texture_hash.h"
#include "runtime/gs/gs_texture_overlay.h" // MKSM: patch 0101
#include "runtime/gs/gs_texture_pack_index.h"
#include "runtime/gs/gs_texture_replacement_hook.h"
#include "runtime/gs/gs_texture_replacer.h"
#include "runtime/gs/gs_texture_replacements.h"
#include "runtime/gs/gs_texture_residency.h"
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
#include <set>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#ifndef _WIN32
#include <fcntl.h> // MKSM: patch 0095, the HD cache mapped into memory
#include <sys/mman.h>
#include <unistd.h>
#endif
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

// MKSM: gs_png_decode.cpp (texture replacements)
// MKSM: texture replacements on or off (gs_texture_replacements.h)
namespace
{
    std::atomic<bool> g_textureReplacementsOn{true};
    std::atomic<bool> g_textureReplacementsAvailable{false};
    std::atomic<unsigned> g_textureScene{~0u}; // MKSM: ps2xTextureReplacementsScene
}

void ps2xTextureReplacementsScene(unsigned scene)
{
    g_textureScene.store(scene, std::memory_order_relaxed);
}

void ps2xSetTextureReplacements(bool on)
{
    g_textureReplacementsOn.store(on, std::memory_order_relaxed);
}

bool ps2xTextureReplacementsAvailable()
{
    return g_textureReplacementsAvailable.load(std::memory_order_relaxed);
}

bool ps2xTextureReplacementsOn()
{
    return g_textureReplacementsOn.load(std::memory_order_relaxed);
}

void ps2xNoteTextureReplacementsAvailable(bool available)
{
    g_textureReplacementsAvailable.store(available, std::memory_order_relaxed);
}

bool ps2xDecodePngRgba8(const std::string &path, std::vector<uint8_t> &pixels, uint32_t &width, uint32_t &height);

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

    // MKSM: texture replacements (PS2X_HD_TEXTURES=<folder of a PCSX2 replacement pack>). paraLLEl-GS reports each
    // cached texture image it makes (gs_texture_replacement_hook.h); the replaceable ones are named as PCSX2 names them
    // from GS memory, read back before the next upload can change it (ProcessGIF), and a pack picture with that name is
    // decoded on a worker thread, made a GPU image on the GS thread, and bound instead of the cached image from then on.
    // The original is shown until the picture is ready. Tagged [mksm-hd].
    struct TextureReplacer
    {
        struct Hd
        {
            enum State : uint8_t { Loading, Ready, Failed, Released } state = Loading; // MKSM: Released (patch 0093)
            Vulkan::ImageHandle image;
            uint32_t width = 0, height = 0;
            std::string name;      // diagnostic (PS2X_HD_TRACE)
            uint64_t binds = 0, cookies = 0;
            GSTexturePack::Key key; // MKSM: its name in the pack
            unsigned scene = ~0u;   // MKSM: the scene it was last used in
            uint64_t bytes = 0, lastUsed = 0; // MKSM: its GPU memory, when it was last drawn or loaded (clockMs)
            // MKSM: patch 0101, texture overlays: the cells painted over it, the game's own texture under them when the
            // pack has no picture of it, and the number of the last load queued (an older one finishing is dropped)
            GSTextureOverlay::SetPtr overlay;
            std::shared_ptr<const std::vector<uint8_t>> base;
            uint32_t baseWidth = 0, baseHeight = 0, seq = 0;
            bool inPack = true;
        };
        struct Job
        {
            Hd *hd;
            std::string path;
            const GSTextureCache::FileEntry *cached = nullptr; // MKSM: read from the pack's cache, not decoded
            uint32_t seq = 0; // MKSM: patch 0101
            GSTextureOverlay::SetPtr overlay;
            std::shared_ptr<const std::vector<uint8_t>> base;
            uint32_t baseWidth = 0, baseHeight = 0;
        };
        struct Decoded
        {
            Hd *hd;
            std::vector<uint8_t> pixels;
            uint32_t width = 0, height = 0;
            bool ok = false;
            uint32_t format = 0, levels = 1; // MKSM: a GSTextureCache::Format with its levels; 0: a decoded PNG
            std::string path;
            uint32_t seq = 0; // MKSM: patch 0101
        };
        // MKSM: the pack's cache (GSTextureCache, made by the launcher when the pack is installed): pictures ready for
        // the GPU, compressed and mipmapped, read instead of decoded. PS2X_HD_CACHE=<file> names it, =0 leaves it.
        GSTextureCache::Reader cache;
        bool cached = false;
        uint64_t fromCache = 0;
        std::atomic<uint64_t> cacheReads{0}, cacheReadMicros{0}; // MKSM: patch 0095, the time the pictures took to read

        // MKSM: patch 0095: the pack's cache kept in memory. The file is mapped and read ahead whole on a thread of low
        // priority (HdCacheReadAhead), so the pictures are copied from memory when they are needed; the pages are the
        // system's file cache, which Windows can still reclaim. PS2X_HD_CACHE_MEMORY=0 reads them from the file.
        struct CacheMemory
        {
            const uint8_t *base = nullptr;
            uint64_t size = 0;
#ifdef _WIN32
            HANDLE file = INVALID_HANDLE_VALUE, mapping = nullptr;
#else
            int fd = -1;
#endif
            std::thread readAhead;
            std::atomic<bool> stop{false};

            bool open(const std::filesystem::path &path)
            {
                std::error_code error;
                size = std::filesystem::file_size(path, error);
                if (error || !size)
                    return false;
#ifdef _WIN32
                file = CreateFileW(path.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE)
                    return false;
                mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
                if (mapping)
                    base = static_cast<const uint8_t *>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
#else
                fd = ::open(path.c_str(), O_RDONLY);
                if (fd >= 0)
                {
                    void *view = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
                    base = view == MAP_FAILED ? nullptr : static_cast<const uint8_t *>(view);
                }
#endif
                if (!base)
                {
                    close();
                    return false;
                }
                readAhead = std::thread([this] { readWhole(); });
                return true;
            }

            void readWhole()
            {
                const auto started = std::chrono::steady_clock::now();
#ifdef _WIN32
                SetThreadDescription(GetCurrentThread(), L"HdCacheReadAhead");
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
                // the system reads the file in large requests (Windows 8 and later)
                struct Range // WIN32_MEMORY_RANGE_ENTRY
                {
                    void *address;
                    SIZE_T bytes;
                };
                using Prefetch = BOOL(WINAPI *)(HANDLE, ULONG_PTR, Range *, ULONG);
                if (auto prefetch = reinterpret_cast<Prefetch>(
                        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "PrefetchVirtualMemory")))
                {
                    Range range{const_cast<uint8_t *>(base), SIZE_T(size)};
                    prefetch(GetCurrentProcess(), 1, &range, 0);
                }
#else
                madvise(const_cast<uint8_t *>(base), size, MADV_WILLNEED);
#endif
                // every page touched once: in memory when the game needs it
                uint64_t sum = 0;
                for (uint64_t at = 0; at < size && !stop.load(std::memory_order_relaxed); at += 4096)
                    sum += static_cast<const volatile uint8_t *>(base)[at];
                if (stop.load(std::memory_order_relaxed))
                    return;
                const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
                std::printf("[mksm-hd] cache in memory: %llu MB read ahead in %.1f s (%u)\n",
                            (unsigned long long)(size >> 20), seconds, unsigned(sum & 1));
                std::fflush(stdout);
            }

            void close()
            {
                stop = true;
                if (readAhead.joinable())
                    readAhead.join();
#ifdef _WIN32
                if (base)
                    UnmapViewOfFile(base);
                if (mapping)
                    CloseHandle(mapping);
                if (file != INVALID_HANDLE_VALUE)
                    CloseHandle(file);
                mapping = nullptr;
                file = INVALID_HANDLE_VALUE;
#else
                if (base)
                    munmap(const_cast<uint8_t *>(base), size);
                if (fd >= 0)
                    ::close(fd);
                fd = -1;
#endif
                base = nullptr;
            }
        } cacheMemory;
        // MKSM: the pictures used in each scene (ps2xTextureReplacementsScene), learned as they are used and kept beside
        // the pack (<folder>.scenes, a line "scene tex clut bits width height" in hex for each); entering a scene queues
        // the ones it used before, so they load during its loading screen instead of when first drawn.
        GSTextureCache::Scenes scenes;
        std::ofstream scenesOut;
        unsigned scene = ~0u;
        uint64_t preloaded = 0;
        // MKSM: the pictures idle longest released from GPU memory (GSTextureResidency): over a budget, or idle for
        // minutes in another scene; loaded again when drawn or when their scene is entered.
        GSTextureResidency::Policy residency;
        uint64_t clockMs = 0, lastResidencyCheck = 0, residentBytes = 0, released = 0, reloaded = 0;
        const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

        bool enabled = false;
        std::filesystem::path root;
        GSTexturePack::PackIndex index;
        std::map<GSTexturePack::Key, Hd> images;         // node addresses are stable: the cookie map points at them
        std::unordered_map<uint64_t, Hd *> cookies;      // cached image -> its replacement
        struct Pending
        {
            GSTextureReplace::Created created;
            uint64_t key = 0;
            bool keyed = false;
        };
        std::vector<Pending> pending;                    // made since the last read of GS memory, not in `results`
        // The block tags of GS memory and what the textures they name were found to be: after the first time a
        // texture is seen, its replacement is found without reading GS memory (the game uploads its textures again
        // every frame, and paraLLEl-GS makes a new image each time).
        GSTextureReplace::BlockTags blockTags;
        std::unordered_map<uint64_t, Hd *> results;      // texture key -> replacement, nullptr for none
        struct TagWrite
        {
            enum Kind : uint8_t { Upload, Unknown, Drawn };
            size_t offset; // where it takes effect in the GIF data being sent
            // Drawn: bitblt = base block | width << 16 | format << 24 | whole pages << 40, trxpos = x | y << 32,
            // trxreg = w | h << 32 (the scissor's rectangle), hash = the drawing (TextureReplacer::targetEvents)
            uint64_t bitblt, trxpos, trxreg, hash;
            Kind kind;
            std::vector<uint8_t> data; // Upload: its pixels, for the copy of GS memory
        };
        std::vector<TagWrite> tagWrites;
        // MKSM: the copy of GS memory kept from the uploads (textures are named from it, not from the GPU), and the
        // buffers the GPU draws into: FRAME, ZBUF and SCISSOR of each context, as last set.
        GSTextureReplace::Shadow shadow;
        uint64_t frameReg[2] = {}, zbufReg[2] = {}, scissorReg[2] = {}, testReg[2] = {};
        bool targetSet[2] = {};
        bool targetDirty[2] = {}; // set since the last drawing: marked when the next drawing starts
        struct TargetEvent
        {
            uint64_t frame, zbuf, scissor;
            unsigned ctx;
        };
        std::vector<TargetEvent> targetEvents; // diagnostic: the drawings that marked blocks Drawn (first 2^20)
        uint64_t shadowNamed = 0, drawnSkips = 0, drawnInPack = 0, shadowChecked = 0, shadowMismatches = 0;
        bool shadowCheck = false; // MKSM: diagnostic (PS2X_HD_SHADOW_CHECK): names from the copy compared with the GPU's
        std::vector<uint8_t> uploadData;
        size_t uploadExpected = 0;
        bool uploading = false;
        uint64_t upBitblt = 0, upTrxpos = 0, upTrxreg = 0;
        uint64_t hits = 0, misses = 0;
        bool wasOn = true;
        // MKSM: diagnostic (PS2X_HD_TRACE): textures not in the pack whose texture hash is (another palette), by format
        bool trace = false;
        std::unordered_map<uint64_t, uint32_t> packTextures; // texture hash -> bits
        uint64_t textureOnly = 0, neither = 0, traced = 0;
        std::map<uint32_t, uint64_t> missesBySize; // bits (psm, TW, TH) -> count
        std::unordered_set<uint64_t> skipSeen;
        std::mutex queueMutex;
        std::condition_variable queueReady;
        std::deque<Job> jobs;
        std::vector<Decoded> decoded;
        bool stopping = false;
        std::thread worker;
        uint64_t skips[size_t(GSTextureReplace::Skip::Count)] = {};
        uint64_t named = 0, unnamed = 0, matched = 0, loaded = 0, failed = 0, bound = 0, vramReads = 0;
        static constexpr size_t kNow = SIZE_MAX; // a tag write outside GIF data
        uint64_t loadedBytes = 0;
        std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();

        void open()
        {
            const char *folder = std::getenv("PS2X_HD_TEXTURES");
            // MKSM: patch 0101: with texture overlays wanted, the replacer runs without a pack too
            const bool overlays = GSTextureOverlay::wanted();
            bool pack = folder && *folder;
            if (pack)
            {
                root = std::filesystem::path(folder);
                if (!GSTexturePack::scanFolder(root, index) || index.entries.empty())
                {
                    std::printf("[mksm-hd] no replacement pictures in %s\n", folder);
                    pack = false;
                    index = {};
                }
            }
            if (!pack && !overlays)
                return;
            enabled = true;
            const char *cacheFile = std::getenv("PS2X_HD_CACHE");
            if (pack && !(cacheFile && std::strcmp(cacheFile, "0") == 0) && !std::getenv("PS2X_HD_SOLID"))
            {
                const std::filesystem::path file = cacheFile && *cacheFile ? std::filesystem::path(cacheFile)
                                                                            : GSTextureCache::pathFor(root);
                std::string why;
                cached = cache.open(file, GSTextureCache::fingerprint(index), why);
                if (cached)
                {
                    std::printf("[mksm-hd] cache: %zu pictures ready (%llu MB) in %s\n", cache.count(),
                                (unsigned long long)(cache.dataBytes() >> 20), file.string().c_str());
                    // MKSM: patch 0095: kept in memory, read ahead
                    const char *memory = std::getenv("PS2X_HD_CACHE_MEMORY");
                    if (!(memory && std::strcmp(memory, "0") == 0) && cacheMemory.open(file))
                        cache.useMemory(cacheMemory.base, cacheMemory.size);
                }
                else
                    std::printf("[mksm-hd] cache not used (%s): %s; the pictures are decoded from the pack\n",
                                why.c_str(), file.string().c_str());
            }
            if (pack)
                openScenes();
            residency = GSTextureResidency::policyFromEnvironment(); // MKSM
            trace = std::getenv("PS2X_HD_TRACE") != nullptr;
            shadowCheck = std::getenv("PS2X_HD_SHADOW_CHECK") != nullptr;
            for (const auto &e : index.entries)
                packTextures[e.first.texHash] = e.first.bits;
            worker = std::thread([this] {
#ifdef _WIN32
                SetThreadDescription(GetCurrentThread(), L"HdTextureLoader"); // MKSM: named for the frame panel
#endif
                decodeLoop();
            });
            ParallelGS::textureReplacementHook.user = this;
            ParallelGS::textureReplacementHook.created = &TextureReplacer::onCreated;
            ParallelGS::textureReplacementHook.replacement = &TextureReplacer::onReplacement;
            g_textureReplacementsAvailable.store(pack, std::memory_order_relaxed);
            if (pack)
                std::printf("[mksm-hd] replacements: %zu pictures in %s (%zu files, %zu not named as PCSX2 names)\n",
                            index.entries.size(), folder, index.filesSeen, index.unparsed);
            if (overlays)
                std::printf("[mksm-hd] texture overlays on%s\n", pack ? "" : " (no replacement pack)");
        }

        void openScenes()
        {
            const std::filesystem::path file = GSTextureCache::Scenes::pathFor(root);
            size_t lines = 0;
            {
                std::ifstream in(file);
                lines = scenes.read(in, index);
            }
            scenesOut.open(file, std::ios::app);
            std::printf("[mksm-hd] scenes: %zu learned (%zu pictures) in %s\n", scenes.keys.size(), lines, file.string().c_str());
        }

        // A picture of the pack as an image to load (queued once).
        Hd *request(const GSTexturePack::Key &key, const GSTexturePack::Entry &entry)
        {
            const auto r = images.try_emplace(key);
            Hd *hd = &r.first->second;
            if (r.second)
            {
                hd->key = key;
                hd->name = entry.path;
                queue(hd);
            }
            return hd;
        }

        // MKSM: patch 0101: a load of a picture queued: the pack's picture, or with an overlay the picture under the
        // cells (the pack's PNG, never the cache's compressed one, or the game's own texture) and the cells
        void queue(Hd *hd)
        {
            Job job{hd, {}, nullptr, ++hd->seq, hd->overlay, hd->base, hd->baseWidth, hd->baseHeight};
            if (hd->inPack)
                job.path = (root / hd->name).string();
            if (!hd->overlay && cached)
                job.cached = cache.find(hd->key);
            std::lock_guard<std::mutex> lock(queueMutex);
            jobs.push_back(std::move(job));
            queueReady.notify_one();
        }

        // MKSM: patch 0101: a texture with overlay cells (the pack may have a picture of it or not)
        Hd *requestOverlay(const GSTexturePack::Key &key, const GSTexturePack::Entry *entry,
                           const GSTextureOverlay::SetPtr &overlay, const uint8_t *vram, const GSTextureReplace::Created &c)
        {
            const auto r = images.try_emplace(key);
            Hd *hd = &r.first->second;
            if (r.second)
            {
                hd->key = key;
                hd->inPack = entry != nullptr;
                hd->name = entry ? entry->path : "overlay";
                if (!entry)
                {
                    auto base = std::make_shared<std::vector<uint8_t>>();
                    if (!GSTextureOverlay::decodeBase(vram, c.regs[0], c.regs[2], c.regs[6], *base, hd->baseWidth, hd->baseHeight))
                    {
                        hd->state = Hd::Failed;
                        return hd;
                    }
                    hd->base = std::move(base);
                }
            }
            if (hd->overlay != overlay)
            {
                hd->overlay = overlay;
                refresh(hd);
            }
            return hd;
        }

        // MKSM: patch 0101: the overlay of a picture changed: composed again (the picture made before stays bound
        // meanwhile); with no overlay left and no pack picture, the original texture again
        void refresh(Hd *hd)
        {
            if (!hd->overlay && !hd->inPack)
            {
                if (hd->state == Hd::Ready)
                    residentBytes -= std::min(residentBytes, hd->bytes);
                hd->image.reset();
                hd->state = Hd::Failed;
                ++hd->seq;
                return;
            }
            if (hd->state != Hd::Ready)
                hd->state = Hd::Loading;
            queue(hd);
        }

        // MKSM: patch 0101: the overlays registered changed: each picture takes its texture's cells as they are now,
        // and the textures are named again (a texture without a picture before may have cells now)
        uint32_t overlayGeneration = 0;
        void overlaysChanged()
        {
            const uint32_t now = GSTextureOverlay::generation();
            if (now == overlayGeneration)
                return;
            overlayGeneration = now;
            results.clear();
            for (auto &im : images)
            {
                GSTextureOverlay::SetPtr o = GSTextureOverlay::find(im.first.texHash, im.first.clutHash);
                if (o != im.second.overlay && (im.second.inPack || im.second.base))
                {
                    im.second.overlay = std::move(o);
                    refresh(&im.second);
                }
            }
        }

        // The scene the game entered: the pictures it used there before, queued now.
        void enterScene()
        {
            const unsigned now = g_textureScene.load(std::memory_order_relaxed);
            if (now == scene)
                return;
            scene = now;
            const std::set<GSTexturePack::Key> *keys = scenes.find(scene);
            if (!keys)
                return;
            size_t queued = 0;
            for (const GSTexturePack::Key &k : *keys)
            {
                const auto it = images.find(k);
                if (it == images.end())
                {
                    if (const GSTexturePack::Entry *e = index.find(k); e && !e->dds)
                    {
                        request(k, *e);
                        ++queued;
                    }
                }
                else if (it->second.state == Hd::Released) // MKSM: released from GPU memory, loaded again
                {
                    reload(&it->second);
                    ++queued;
                }
            }
            preloaded += queued;
            std::printf("[mksm-hd] scene %u: %zu pictures used there before, %zu queued\n", scene, keys->size(), queued);
        }

        // MKSM: a picture released from GPU memory, queued to load again.
        void reload(Hd *hd)
        {
            hd->state = Hd::Loading;
            ++reloaded;
            queue(hd); // MKSM: patch 0101
        }

        // MKSM: releases the pictures GSTextureResidency picks (GS thread, every 2 s). paraLLEl-GS holds the images a
        // render pass samples until the GPU is done with them, so the handle is let go at once.
        void releaseIdle()
        {
            if (clockMs - lastResidencyCheck < 2000)
                return;
            lastResidencyCheck = clockMs;
            const std::set<GSTexturePack::Key> *inScene = scenes.find(scene);
            std::vector<GSTextureResidency::Picture> resident;
            std::vector<Hd *> byId;
            for (auto &im : images)
                if (im.second.state == Hd::Ready)
                {
                    resident.push_back({byId.size(), im.second.bytes, im.second.lastUsed, inScene && inScene->count(im.first)});
                    byId.push_back(&im.second);
                }
            const std::vector<size_t> out = GSTextureResidency::chooseReleases(std::move(resident), clockMs, residency);
            uint64_t freed = 0;
            for (size_t id : out)
            {
                Hd *hd = byId[id];
                hd->image.reset();
                hd->state = Hd::Released;
                residentBytes -= std::min(residentBytes, hd->bytes);
                freed += hd->bytes;
            }
            released += out.size();
            if (!out.empty() && trace)
                std::printf("[mksm-hd] released %zu pictures (%llu MB), %llu MB in GPU memory\n", out.size(),
                            (unsigned long long)(freed >> 20), (unsigned long long)(residentBytes >> 20));
        }

        // A picture used in the scene it is in: learned for that scene.
        void usedInScene(Hd *hd)
        {
            if (hd->scene == scene || scene == ~0u)
                return;
            hd->scene = scene;
            scenes.learn(scene, hd->key, scenesOut ? &scenesOut : nullptr);
        }

        void close()
        {
            if (!enabled)
                return;
            ParallelGS::textureReplacementHook = {};
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                stopping = true;
            }
            queueReady.notify_all();
            if (worker.joinable())
                worker.join();
            cache.useMemory(nullptr, 0); // MKSM: patch 0095
            cacheMemory.close();
            enabled = false;
        }

        void decodeLoop()
        {
            for (;;)
            {
                Job job;
                {
                    std::unique_lock<std::mutex> lock(queueMutex);
                    queueReady.wait(lock, [this] { return stopping || !jobs.empty(); });
                    if (stopping)
                        return;
                    job = std::move(jobs.front());
                    jobs.pop_front();
                }
                Decoded d;
                d.hd = job.hd;
                d.path = job.path;
                d.seq = job.seq; // MKSM: patch 0101
                const auto readStarted = std::chrono::steady_clock::now();
                if (job.overlay) // MKSM: patch 0101: the picture under the cells, then the cells
                {
                    if (job.base)
                    {
                        d.pixels = *job.base;
                        d.width = job.baseWidth;
                        d.height = job.baseHeight;
                        // the game's own texture made 1024 wide or high (bilinear), so the cells' pictures keep detail
                        const uint32_t side = std::max(d.width, d.height);
                        GSTextureOverlay::upscale(d.pixels, d.width, d.height, side && side < 1024 ? 1024 / side : 1);
                        d.ok = true;
                    }
                    else
                        d.ok = ps2xDecodePngRgba8(job.path, d.pixels, d.width, d.height);
                    if (d.ok)
                        GSTextureOverlay::compose(d.pixels, d.width, d.height, *job.overlay);
                }
                else if (job.cached && cache.read(*job.cached, d.pixels)) // MKSM: ready for the GPU, only read
                {
                    cacheReads.fetch_add(1, std::memory_order_relaxed); // MKSM: patch 0095
                    cacheReadMicros.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                                           std::chrono::steady_clock::now() - readStarted).count()),
                                              std::memory_order_relaxed);
                    d.width = job.cached->width;
                    d.height = job.cached->height;
                    d.levels = job.cached->levels;
                    d.format = job.cached->format;
                    d.ok = true;
                }
                else
                    d.ok = ps2xDecodePngRgba8(job.path, d.pixels, d.width, d.height);
                std::lock_guard<std::mutex> lock(queueMutex);
                decoded.push_back(std::move(d));
            }
        }

        static void onCreated(void *user, uint64_t cookie, const uint64_t *regs, const uint32_t *rect, uint32_t samples,
                              bool longTerm)
        {
            auto &self = *static_cast<TextureReplacer *>(user);
            self.cookies.erase(cookie); // a pooled image made again for another texture
            if (!self.wasOn)
                return;
            GSTextureReplace::Created c;
            c.cookie = cookie;
            std::copy(regs, regs + 7, c.regs);
            std::copy(rect, rect + 5, c.rect);
            c.samples = samples;
            c.longTerm = longTerm;
            const GSTextureReplace::Skip skip = GSTextureReplace::eligibility(c);
            ++self.skips[size_t(skip)];
            if (skip != GSTextureReplace::Skip::None)
            {
                if (self.trace)
                {
                    const uint64_t what = (uint64_t(skip) << 56) | (c.regs[0] & 0x3fffffffffull);
                    if (self.skipSeen.insert(what).second && self.skipSeen.size() <= 60)
                        std::printf("[mksm-hd] skip %s: tex0 %llx rect %u,%u %ux%u levels %u clamp %llx\n",
                                    GSTextureReplace::skipName(skip), (unsigned long long)c.regs[0], c.rect[0],
                                    c.rect[1], c.rect[2], c.rect[3], c.rect[4], (unsigned long long)c.regs[3]);
                }
                return;
            }
            Pending p;
            p.created = c;
            p.keyed = self.blockTags.key(c, p.key);
            if (p.keyed)
            {
                const auto it = self.results.find(p.key);
                if (it != self.results.end())
                {
                    ++self.hits;
                    if (it->second && it->second->state != Hd::Failed)
                        { self.cookies[cookie] = it->second; ++it->second->cookies; }
                    return;
                }
            }
            ++self.misses;
            self.pending.push_back(p);
        }

        // Whether replacements are on for the GIF data being sent (GS thread). Switched on again, what was followed
        // before is forgotten: the uploads made while off were not seen.
        bool active()
        {
            if (!enabled)
                return false;
            // the uploads are followed while replacements are off too (the copy of GS memory and the block tags stay
            // right), so switched on, the textures already in GS memory are named again from the copy
            const bool on = g_textureReplacementsOn.load(std::memory_order_relaxed);
            if (on && !wasOn)
            {
                pending.clear();
                cookies.clear();
            }
            wasOn = on;
            return true;
        }

        // A transfer begins (TRXDIR): an upload is followed to its end; a local copy gives its blocks new tags.
        void transferStarted(uint64_t bitblt, uint64_t trxpos, uint64_t trxreg, uint32_t direction, size_t bytes,
                             size_t offset)
        {
            if (uploading && !uploadData.empty()) // the last upload was left unfinished
                tagWrites.push_back({offset, upBitblt, upTrxpos, upTrxreg, 0, TagWrite::Unknown, {}});
            uploading = false;
            uploadData.clear();
            if (direction == 2)
                tagWrites.push_back({offset, bitblt, trxpos, trxreg, 0, TagWrite::Unknown, {}});
            else if (direction == 0 && bytes)
            {
                uploading = true;
                uploadExpected = bytes;
                upBitblt = bitblt;
                upTrxpos = trxpos;
                upTrxreg = trxreg;
                uploadData.reserve(bytes);
            }
        }

        // Upload data; true when it completed the upload (its tag write takes effect at `offset`).
        bool uploaded(const uint8_t *data, size_t size, size_t offset)
        {
            if (!uploading)
                return false;
            const size_t n = std::min(size, uploadExpected - uploadData.size());
            uploadData.insert(uploadData.end(), data, data + n);
            if (uploadData.size() < uploadExpected)
                return false;
            const uint64_t where[3] = {upBitblt >> 32, upTrxpos >> 32, upTrxreg};
            const uint64_t hash = XXH3_64bits_withSeed(uploadData.data(), uploadData.size(), XXH3_64bits(where, sizeof where));
            tagWrites.push_back({offset, upBitblt, upTrxpos, upTrxreg, hash, TagWrite::Upload, std::move(uploadData)});
            uploading = false;
            uploadData = {};
            return true;
        }

        // MKSM: the height of a context's buffers: down to its scissor's last row (512 before a scissor is set)
        uint32_t targetHeight(unsigned ctx) const
        {
            return scissorReg[ctx] ? (uint32_t(scissorReg[ctx] >> 48) & 0x7ff) + 1u : 512u;
        }

        // MKSM: FRAME, ZBUF or SCISSOR of a context set; its buffers are marked Drawn when the next drawing starts
        // (flushTargets), with the registers as they are then: a FRAME set before its SCISSOR would otherwise mark
        // the new buffer down to the old scissor's height, over the textures after it.
        bool targetRegister(uint8_t addr, uint64_t value)
        {
            unsigned ctx;
            if (addr == 0x4c || addr == 0x4d) // FRAME_1, FRAME_2
                frameReg[ctx = addr - 0x4cu] = value;
            else if (addr == 0x4e || addr == 0x4f) // ZBUF_1, ZBUF_2
                zbufReg[ctx = addr - 0x4eu] = value;
            else if (addr == 0x40 || addr == 0x41) // SCISSOR_1, SCISSOR_2
                scissorReg[ctx = addr - 0x40u] = value;
            else if (addr == 0x47 || addr == 0x48) // TEST_1, TEST_2 (ZTE: whether depth is written at all)
            {
                ctx = addr - 0x47u;
                const bool was = (testReg[ctx] >> 16) & 1;
                testReg[ctx] = value;
                if (was == bool((value >> 16) & 1))
                    return true; // the same buffers
            }
            else
                return false;
            targetSet[ctx] = true;
            targetDirty[ctx] = true;
            return true;
        }

        // MKSM: a drawing starts (a vertex, PRIM, or a GIF tag that is not A+D only): the buffers of each context set
        // since the last one are Drawn from `offset` on, within their scissor.
        void flushTargets(size_t offset)
        {
            for (unsigned ctx = 0; ctx < 2; ++ctx)
            {
                if (!targetDirty[ctx])
                    continue;
                targetDirty[ctx] = false;
                const uint64_t frame = frameReg[ctx], zbuf = zbufReg[ctx], sc = scissorReg[ctx];
                const uint32_t fbw = uint32_t(frame >> 16) & 0x3f;
                uint32_t x0 = 0, x1 = std::max<uint32_t>(1u, fbw) * 64u - 1u, y0 = 0, y1 = 511u;
                if (sc)
                {
                    x0 = uint32_t(sc) & 0x7ff;
                    x1 = uint32_t(sc >> 16) & 0x7ff;
                    y0 = uint32_t(sc >> 32) & 0x7ff;
                    y1 = uint32_t(sc >> 48) & 0x7ff;
                }
                if (x1 < x0 || y1 < y0)
                    continue; // nothing can be drawn
                uint32_t event = 0;
                if (targetEvents.size() < (size_t(1) << 20))
                {
                    targetEvents.push_back({frame, zbuf, sc, ctx});
                    event = uint32_t(targetEvents.size());
                }
                const uint64_t rect = uint64_t(x0) | uint64_t(y0) << 32;
                const uint64_t size = uint64_t(x1 - x0 + 1u) | uint64_t(y1 - y0 + 1u) << 32;
                if (uint32_t(frame >> 32) != 0xffffffffu) // FBMSK: not every bit masked
                {
                    const uint32_t fbp = (uint32_t(frame) & 0x1ff) * 32u;
                    uint32_t psm = uint32_t(frame >> 24) & 0x3f;
                    uint64_t whole = 0;
                    if ((psm & 0x30) == 0x30) // drawn as a depth format: whole pages of the colour format of its size
                    {
                        psm = (psm & 0xf) < 2 ? 0x00u : 0x02u;
                        whole = 1;
                    }
                    tagWrites.push_back({offset, uint64_t(fbp) | uint64_t(fbw) << 16 | uint64_t(psm) << 24 | whole << 40,
                                         rect, size, event, TagWrite::Drawn, {}});
                }
                // depth is written with the depth test on (ZTE; off, the GS reads and writes no depth, as PCSX2 does)
                // and ZMSK clear
                if (((testReg[ctx] >> 16) & 1) && !((zbuf >> 32) & 1))
                {
                    // whole pages of the colour format of its size (Z32, Z24: CT32; Z16, Z16S: CT16)
                    const uint32_t zbp = (uint32_t(zbuf) & 0x1ff) * 32u, psm = (uint32_t(zbuf >> 24) & 0xf) < 2 ? 0x00u : 0x02u;
                    tagWrites.push_back({offset, uint64_t(zbp) | uint64_t(fbw) << 16 | uint64_t(psm) << 24 | uint64_t(1) << 40,
                                         rect, size, event, TagWrite::Drawn, {}});
                }
            }
        }

        // MKSM: whether a texture image reads a page of a buffer being drawn into now (its content may be newer than
        // the copy of GS memory, whatever the tags say).
        bool readsTarget(const GSTextureReplace::Created &c) const
        {
            bool hit = false;
            GSTextureReplace::BlockTags::forEachKeyPage(c, [&](uint32_t page) {
                page &= GSTextureReplace::BlockTags::kPages - 1;
                for (unsigned ctx = 0; ctx < 2 && !hit; ++ctx)
                {
                    if (!targetSet[ctx])
                        continue;
                    const uint32_t fbw = std::max<uint32_t>(1u, uint32_t(frameReg[ctx] >> 16) & 0x3f);
                    // whole rows of pages: 32 lines in a 32-bit buffer, 64 in a 16-bit one (counted as 32, wider)
                    const uint32_t pages = fbw * ((targetHeight(ctx) + 31u) / 32u);
                    const bool depth = ((testReg[ctx] >> 16) & 1) && !((zbufReg[ctx] >> 32) & 1);
                    for (const uint64_t reg : {frameReg[ctx], depth ? zbufReg[ctx] : frameReg[ctx]})
                    {
                        const uint32_t first = uint32_t(reg) & 0x1ff;
                        if (page >= first && page < first + pages)
                            hit = true;
                    }
                }
            });
            return hit;
        }

        void applyTagWrites(size_t upTo)
        {
            size_t i = 0;
            for (; i < tagWrites.size() && tagWrites[i].offset <= upTo; ++i)
            {
                const TagWrite &w = tagWrites[i];
                const uint32_t dbp = uint32_t(w.bitblt >> 32) & 0x3fff, dbw = uint32_t(w.bitblt >> 48) & 0x3f;
                const uint32_t dpsm = uint32_t(w.bitblt >> 56) & 0x3f;
                const uint32_t x = uint32_t(w.trxpos >> 32) & 0x7ff, y = uint32_t(w.trxpos >> 48) & 0x7ff;
                const uint32_t rw = uint32_t(w.trxreg) & 0xfff, rh = uint32_t(w.trxreg >> 32) & 0xfff;
                if (w.kind == TagWrite::Drawn)
                {
                    const uint32_t bw = std::max<uint32_t>(1u, uint32_t(w.bitblt >> 16) & 0xff);
                    blockTags.drawn(uint32_t(w.bitblt) & 0xffff, bw, uint32_t(w.bitblt >> 24) & 0xff, uint32_t(w.trxpos),
                                    uint32_t(w.trxpos >> 32), uint32_t(w.trxreg), uint32_t(w.trxreg >> 32),
                                    ((w.bitblt >> 40) & 1) != 0, uint32_t(w.hash));
                }
                else if (w.kind == TagWrite::Upload && shadow.write(w.bitblt, w.trxpos, w.trxreg, w.data.data(), w.data.size(), &blockTags))
                    blockTags.upload(dbp, dbw, dpsm, x, y, rw, rh, w.hash);
                else // a local copy, an upload left unfinished, or one of a format the copy does not write
                    blockTags.unknown(dbp, dbw, dpsm, x, y, rw, rh);
            }
            tagWrites.erase(tagWrites.begin(), tagWrites.begin() + ptrdiff_t(i));
        }

        static Vulkan::ImageHandle onReplacement(void *user, uint64_t cookie)
        {
            auto &self = *static_cast<TextureReplacer *>(user);
            if (!self.wasOn)
                return {};
            const auto it = self.cookies.find(cookie);
            if (it == self.cookies.end())
                return {};
            it->second->lastUsed = self.clockMs; // MKSM
            if (it->second->state == Hd::Released) // MKSM: released from GPU memory: the original until loaded again
                self.reload(it->second);
            if (it->second->state != Hd::Ready)
                return {};
            ++self.bound;
            ++it->second->binds;
            return it->second->image;
        }

        // Names the images made since the last call from GS memory as it is now (before any later upload).
        template <typename Gs>
        void resolve(Gs &gs)
        {
            overlaysChanged(); // MKSM: patch 0101
            if (pending.empty())
                return;
            // MKSM: named from the copy of GS memory when every page it reads was written by uploads only; from GS
            // memory read back from the GPU (one read for all) only when a page's content is not known
            const uint8_t *gpuVram = nullptr;
            auto readGpu = [&]() {
                if (!gpuVram)
                {
                    gpuVram = static_cast<const uint8_t *>(gs.map_vram_read(0, GSTextureHash::kVramSize));
                    ++vramReads;
                }
                return gpuVram;
            };
            if (results.size() > (size_t(1) << 20))
                results.clear();
            for (const Pending &p : pending)
            {
                const GSTextureReplace::Created &c = p.created;
                Hd *hd = nullptr;
                const auto known = p.keyed ? results.find(p.key) : results.end();
                if (known != results.end())
                    hd = known->second;
                else
                {
                    const uint8_t state = blockTags.state(c);
                    const bool drawn = state == GSTextureReplace::BlockTags::Drawn || readsTarget(c);
                    const uint8_t *vram = nullptr;
                    if (drawn)
                    {
                        ++drawnSkips; // drawn by the GPU: not a texture of the pack
                        GSTexturePack::Key theirs;
                        if (shadowCheck && GSTextureReplace::keyOf(readGpu(), c, theirs) && index.find(theirs))
                        {
                            ++drawnInPack; // diagnostic: set aside, but the GPU's content is a texture of the pack
                            if (drawnInPack <= 20)
                            {
                                const uint32_t evp = blockTags.drawnEvent(c), ev = evp & 0x7fffffffu;
                                const TargetEvent e = ev && ev <= targetEvents.size() ? targetEvents[ev - 1] : TargetEvent{};
                                std::printf("[mksm-hd] drawn but in the pack: tex0 %llx clut-load %llx state %u target %d; "
                                            "marked (%s) by drawing %u (of %zu): ctx %u frame %llx zbuf %llx scissor %llx\n",
                                            (unsigned long long)c.regs[0], (unsigned long long)c.regs[6], unsigned(state),
                                            int(readsTarget(c)), evp >> 31 ? "palette" : "texture", ev, targetEvents.size(), e.ctx,
                                            (unsigned long long)e.frame, (unsigned long long)e.zbuf,
                                            (unsigned long long)e.scissor);
                            }
                        }
                    }
                    else if (state == GSTextureReplace::BlockTags::Valid)
                    {
                        vram = shadow.vram.data();
                        ++shadowNamed;
                        if (shadowCheck)
                        {
                            GSTexturePack::Key mine, theirs;
                            const bool a = GSTextureReplace::keyOf(vram, c, mine);
                            const bool b = GSTextureReplace::keyOf(readGpu(), c, theirs);
                            ++shadowChecked;
                            if (a != b || (a && (mine.texHash != theirs.texHash || mine.clutHash != theirs.clutHash)))
                            {
                                if (++shadowMismatches <= 20)
                                    std::printf("[mksm-hd] copy differs: tex0 %llx clut-load %llx: copy %llx-%llx, "
                                                "GPU %llx-%llx\n",
                                                (unsigned long long)c.regs[0], (unsigned long long)c.regs[6],
                                                (unsigned long long)mine.texHash, (unsigned long long)mine.clutHash,
                                                (unsigned long long)theirs.texHash, (unsigned long long)theirs.clutHash);
                            }
                        }
                    }
                    else
                        vram = readGpu();
                    GSTexturePack::Key key;
                    const GSTexturePack::Entry *entry = nullptr;
                    bool keyed = false; // MKSM: patch 0101
                    if (vram && GSTextureReplace::keyOf(vram, c, key))
                    {
                        keyed = true;
                        ++named;
                        entry = index.find(key);
                        if (trace && !entry)
                        {
                            const bool texOnly = packTextures.count(key.texHash) != 0;
                            ++(texOnly ? textureOnly : neither);
                            ++missesBySize[key.bits];
                            if (++traced <= 40)
                                std::printf("[mksm-hd] miss %s: %llx-%llx-%08x tex0 %llx clut-load %llx rect %u,%u %ux%u "
                                            "levels %u\n", texOnly ? "texture-only" : "neither",
                                            (unsigned long long)key.texHash, (unsigned long long)key.clutHash, key.bits,
                                            (unsigned long long)c.regs[0], (unsigned long long)c.regs[6], c.rect[0],
                                            c.rect[1], c.rect[2], c.rect[3], c.rect[4]);
                        }
                    }
                    else if (vram)
                        ++unnamed;
                    // MKSM: patch 0101: cells painted over it (over the pack's picture, or over the game's own)
                    GSTextureOverlay::SetPtr overlay;
                    if (keyed && (!entry || !entry->dds))
                        overlay = GSTextureOverlay::find(key.texHash, key.clutHash);
                    if (overlay)
                        hd = requestOverlay(key, entry && !entry->dds ? entry : nullptr, overlay, vram, c);
                    else if (entry && !entry->dds)
                    {
                        ++matched;
                        const bool fresh = !images.count(key);
                        hd = request(key, *entry);
                        if (fresh && trace)
                            std::printf("[mksm-hd] match %s tex0 %llx rect %u,%u %ux%u levels %u\n",
                                        entry->path.c_str(), (unsigned long long)c.regs[0], c.rect[0], c.rect[1],
                                        c.rect[2], c.rect[3], c.rect[4]);
                    }
                    if (p.keyed)
                        results[p.key] = hd;
                }
                if (hd && hd->state != Hd::Failed)
                {
                    cookies[c.cookie] = hd;
                    ++hd->cookies;
                    usedInScene(hd); // MKSM
                }
            }
            pending.clear();
        }

        // Makes the decoded pictures GPU images (GS thread).
        void upload(Vulkan::Device &device)
        {
            clockMs = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()); // MKSM
            enterScene(); // MKSM
            std::vector<Decoded> ready;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                ready.swap(decoded);
            }
            for (Decoded &d : ready)
            {
                if (d.seq != d.hd->seq) // MKSM: patch 0101: a later load of it is queued
                    continue;
                if (!d.ok)
                {
                    d.hd->state = Hd::Failed;
                    ++failed;
                    continue;
                }
                if (std::getenv("PS2X_HD_SOLID")) // MKSM: diagnostic, every replacement flat magenta (alpha 128)
                    for (size_t i = 0; i + 3 < d.pixels.size(); i += 4)
                    {
                        d.pixels[i] = 255;
                        d.pixels[i + 1] = 0;
                        d.pixels[i + 2] = 255;
                        d.pixels[i + 3] = 128;
                    }
                if (d.hd->state == Hd::Ready) // MKSM: patch 0101: composed again, the picture it replaces
                    residentBytes -= std::min(residentBytes, d.hd->bytes);
                // with a mip chain: a mipmapped draw samples level LOD of the replacement (4x of GS level LOD)
                if (d.format) // MKSM: from the cache, its levels made ahead
                {
                    const auto format = GSTextureCache::Format(d.format);
                    auto info = Vulkan::ImageCreateInfo::immutable_2d_image(
                        d.width, d.height, format == GSTextureCache::BC7 ? VK_FORMAT_BC7_UNORM_BLOCK : VK_FORMAT_R8G8B8A8_UNORM);
                    info.levels = d.levels;
                    std::vector<Vulkan::ImageInitialData> levels(d.levels);
                    size_t at = 0;
                    for (uint32_t l = 0; l < d.levels; ++l)
                    {
                        levels[l] = {d.pixels.data() + at, 0, 0};
                        at += size_t(GSTextureCache::levelBytes(format, GSTextureCache::levelWidth(d.width, l),
                                                                GSTextureCache::levelHeight(d.height, l)));
                    }
                    d.hd->image = device.create_image(info, levels.data());
                    if (!d.hd->image)
                    {
                        // the GPU cannot make it (no BC7): the PNG instead
                        std::lock_guard<std::mutex> lock(queueMutex);
                        jobs.push_back({d.hd, d.path, nullptr, d.seq});
                        queueReady.notify_one();
                        continue;
                    }
                    ++fromCache;
                }
                else
                {
                    const auto info = Vulkan::ImageCreateInfo::immutable_2d_image(d.width, d.height, VK_FORMAT_R8G8B8A8_UNORM, true);
                    Vulkan::ImageInitialData initial = {d.pixels.data(), 0, 0};
                    d.hd->image = device.create_image(info, &initial);
                }
                if (!d.hd->image)
                {
                    d.hd->state = Hd::Failed;
                    ++failed;
                    continue;
                }
                d.hd->width = d.width;
                d.hd->height = d.height;
                d.hd->state = Hd::Ready;
                d.hd->bytes = d.format ? d.pixels.size() : d.pixels.size() / 3 * 4; // MKSM: a PNG gets its mips on the GPU
                d.hd->lastUsed = clockMs;
                residentBytes += d.hd->bytes;
                loadedBytes += d.pixels.size();
                if (++loaded <= 5 && !d.format)
                {
                    uint8_t alphaMax = 0;
                    for (size_t i = 3; i < d.pixels.size(); i += 4)
                        alphaMax = std::max(alphaMax, d.pixels[i]);
                    std::printf("[mksm-hd] loaded %ux%u (alpha up to %u)\n", d.width, d.height, unsigned(alphaMax));
                }
            }
            releaseIdle(); // MKSM
            report();
        }

        void report()
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastReport < std::chrono::seconds(10))
                return;
            lastReport = now;
            std::printf("[mksm-hd] images: replaceable %llu (named %llu, unnamed %llu, in the pack %llu), loaded %llu "
                        "(%llu MB, from the cache %llu in %llu ms, ahead %llu, again %llu), in GPU memory %llu MB (released %llu), failed %llu, bound %llu, GS memory reads %llu, named from the copy %llu (checked "
                        "%llu, differing %llu), drawn %llu (in the pack %llu), known %llu, new %llu; skipped:",
                        (unsigned long long)skips[0], (unsigned long long)named, (unsigned long long)unnamed,
                        (unsigned long long)matched, (unsigned long long)loaded,
                        (unsigned long long)(loadedBytes >> 20), (unsigned long long)fromCache,
                        (unsigned long long)(cacheReadMicros.load(std::memory_order_relaxed) / 1000), (unsigned long long)preloaded,
                        (unsigned long long)reloaded, (unsigned long long)(residentBytes >> 20), (unsigned long long)released,
                        (unsigned long long)failed,
                        (unsigned long long)bound, (unsigned long long)vramReads, (unsigned long long)shadowNamed,
                        (unsigned long long)shadowChecked, (unsigned long long)shadowMismatches,
                        (unsigned long long)drawnSkips, (unsigned long long)drawnInPack, (unsigned long long)hits,
                        (unsigned long long)misses);
            for (size_t i = 1; i < size_t(GSTextureReplace::Skip::Count); ++i)
                if (skips[i])
                    std::printf(" %s %llu,", GSTextureReplace::skipName(GSTextureReplace::Skip(i)),
                                (unsigned long long)skips[i]);
            std::printf("\n");
            if (trace)
            {
                std::printf("[mksm-hd] misses: texture-only %llu, neither %llu; by bits:", (unsigned long long)textureOnly,
                            (unsigned long long)neither);
                for (const auto &m : missesBySize)
                    std::printf(" %x:%llu", m.first, (unsigned long long)m.second);
                std::printf("\n");
                for (const auto &im : images)
                    std::printf("[mksm-hd] picture %s: %ux%u, %llu images named, %llu binds\n", im.second.name.c_str(),
                                im.second.width, im.second.height, (unsigned long long)im.second.cookies,
                                (unsigned long long)im.second.binds);
            }
            std::fflush(stdout);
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
        uint64_t bitblt = 0, trxreg = 0, trxpos = 0;
        size_t gifOffset = TextureReplacer::kNow; // MKSM: where the register being observed ends in the GIF data
        GSTransferSnapshot transfer;
        size_t transferBytes = 0, uploadedBytes = 0;
        std::array<uint8_t, 8> uploadTail{};
        size_t uploadTailSize = 0;
        std::array<uint8_t, 16> fifoTail{};
        size_t fifoOffset = 16;
        mutable uint64_t readbacks = 0;
        TextureProbe probe; // MKSM: diagnostic (PS2X_HD_PROBE)
        TextureReplacer replacer; // MKSM: texture replacements (PS2X_HD_TEXTURES)
        bool replacing = false;   // MKSM: replacements on for the data being sent (TextureReplacer::active)
        std::vector<size_t> imageStarts; // MKSM: where IMAGE data begins in the GIF data being sent (replacer)

        void observeRegister(uint8_t addr, uint64_t value)
        {
            if (addr == GS_REG_BITBLTBUF)
                bitblt = value;
            if (addr == GS_REG_TRXREG)
                trxreg = value;
            if (addr == GS_REG_TRXPOS)
                trxpos = value;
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
                if (replacing)
                {
                    replacer.transferStarted(bitblt, trxpos, trxreg, transfer.direction, transferBytes, gifOffset);
                    if (gifOffset != TextureReplacer::kNow)
                        imageStarts.push_back(gifOffset);
                }
            }

            // MKSM: the buffers drawn into, marked when a drawing starts (a vertex or PRIM given with A+D here); their
            // marks take effect at the next split of the GIF data (splitting a packet at these registers breaks
            // paraLLEl-GS's picture), and readsTarget covers the buffers set now
            if (replacing)
            {
                if (addr <= 0x05 || addr == 0x0c || addr == 0x0d) // PRIM, RGBAQ, ST, UV, XYZF2, XYZ2, XYZF3, XYZ3
                    replacer.flushTargets(gifOffset);
                else
                    replacer.targetRegister(addr, value);
            }
            if (addr == GS_REG_HWREG)
            {
                observeImage(8);
                uint8_t bytes[8];
                std::memcpy(bytes, &value, 8);
                if (replacing && replacer.uploaded(bytes, 8, gifOffset) && gifOffset != TextureReplacer::kNow)
                    imageStarts.push_back(gifOffset);
            }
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
                    if (replacing && state.tag.FLG < 2) // MKSM: a tag that draws (PRIM, REGLIST, or not A+D only)
                    {
                        bool draws = state.tag.PRE || state.tag.FLG == 1;
                        const uint64_t descriptors = word(data + offset + 8);
                        const unsigned n = state.tag.NREG ? state.tag.NREG : 16;
                        for (unsigned r = 0; r < n && !draws; ++r)
                            draws = ((descriptors >> (r * 4)) & 15) != 14;
                        if (draws && state.tag.NLOOP)
                            replacer.flushTargets(offset);
                    }
                    offset += 16;
                    continue;
                }
                unsigned nreg = state.tag.NREG ? state.tag.NREG : 16;
                if (state.tag.FLG >= 2)
                {
                    size_t count = std::min<size_t>(state.tag.NLOOP - state.loop, (size - offset) / 16);
                    if (replacing)
                    {
                        imageStarts.push_back(offset); // MKSM: name the textures made so far before this upload
                        replacer.uploaded(data + offset, count * 16, offset);
                    }
                    observeImage(count * 16);
                    state.loop += uint32_t(count);
                    offset += count * 16;
                }
                else
                {
                    // Only packed A+D can address the transfer registers (>= 0x50).
                    const uint64_t descriptors = word(reinterpret_cast<const uint8_t *>(&state.tag) + 8);
                    if (state.tag.FLG == 0 && ((descriptors >> (state.reg * 4)) & 15) == 14)
                    {
                        gifOffset = offset + 16;
                        observeRegister(uint8_t(word(data + offset + 8) & 127), word(data + offset));
                        gifOffset = TextureReplacer::kNow;
                    }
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
            replacer.open();
        }

        ~ParallelBackend() override
        {
            Lock lock(mutex);
            gs.flush();
            vulkan.device.wait_idle();
            replacer.close(); // MKSM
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
            imageStarts.clear();
            replacing = replacer.active(); // MKSM
            observeGIF(path, data, size);
            if (replacing)
            {
                // MKSM: the textures a draw makes are named from GS memory before the next upload can change it
                replacer.upload(vulkan.device);
                size_t from = 0;
                for (size_t start : imageStarts)
                {
                    if (start > from)
                        gs.gif_transfer(path, data + from, uint32_t(start - from));
                    from = std::max(from, start);
                    replacer.resolve(gs);
                    replacer.applyTagWrites(start);
                }
                if (size > from)
                    gs.gif_transfer(path, data + from, uint32_t(size - from));
                replacer.resolve(gs);
                replacer.applyTagWrites(TextureReplacer::kNow);
            }
            else
                gs.gif_transfer(path, data, size);
            if (probe.enabled)
                probe.process(gs);
        }

        void WriteRegisterRaw(uint8_t addr, uint64_t value) override
        {
            Lock lock(mutex);
            if (addr >= 128)
                return; // Reserved addresses never index upstream's 128-entry table.
            replacing = replacer.active(); // MKSM
            observeRegister(addr, value);
            if (replacing)
                replacer.applyTagWrites(TextureReplacer::kNow); // MKSM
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
            replacing = replacer.active(); // MKSM
            if (replacing && replacer.uploaded(data, size, TextureReplacer::kNow))
                replacer.applyTagWrites(TextureReplacer::kNow); // MKSM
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
