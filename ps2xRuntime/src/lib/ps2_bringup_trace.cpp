// MKSM: the bring-up diagnostics of a recompiled game (runtime/ps2_bringup_trace.h).
#include "runtime/ps2_bringup_trace.h"

#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_types.h"
#include "ps2x/iop/iop_types.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#pragma comment(lib, "dbghelp.lib")
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <thread>
#include <unordered_map>
#include <utility>

namespace ps2_bringup
{
    namespace
    {
        constexpr uint32_t kRamSize = 0x02000000u;
        constexpr uint32_t kDefaultCodeStart = 0x00100000u;
        uint32_t g_codeStart = 0u;
        uint32_t g_codeEnd = 0u;

        uint32_t readU32(const uint8_t *rdram, uint32_t address)
        {
            uint32_t value = 0;
            std::memcpy(&value, rdram + (address & 0x1FFFFFFFu), sizeof(value));
            return value;
        }

        std::vector<WatchRange> g_watches;
    }

    std::vector<WatchRange> parseWatchList(const char *list, size_t capacity)
    {
        std::vector<WatchRange> watches;
        if (!list || !*list)
            return watches;
        const char *cursor = list;
        while (*cursor && watches.size() < capacity)
        {
            bool indirect = false;
            if (*cursor == '*')
            {
                indirect = true;
                ++cursor;
            }
            char *end = nullptr;
            const unsigned long address = std::strtoul(cursor, &end, 16);
            if (end == cursor)
                break;
            unsigned long words = 4;
            if (*end == ':')
                words = std::strtoul(end + 1, &end, 10);
            cursor = (*end == ',') ? end + 1 : end;
            watches.push_back(WatchRange{static_cast<uint32_t>(address), static_cast<uint32_t>(words > 64 ? 64 : words), indirect});
        }
        return watches;
    }

    std::vector<uint32_t> parseAddressList(const char *list, size_t capacity)
    {
        std::vector<uint32_t> addresses;
        if (!list || !*list)
            return addresses;
        const char *cursor = list;
        while (*cursor && addresses.size() < capacity)
        {
            char *end = nullptr;
            const unsigned long address = std::strtoul(cursor, &end, 16);
            if (end == cursor)
                break;
            cursor = (*end == ',') ? end + 1 : end;
            addresses.push_back(static_cast<uint32_t>(address));
        }
        return addresses;
    }

    void setCodeRange(uint32_t start, uint32_t end)
    {
        g_codeStart = start;
        g_codeEnd = end;
    }

    std::vector<uint32_t> findCallReturns(const uint8_t *rdram, uint32_t sp, uint32_t codeStart, uint32_t codeEnd,
                                          size_t maxFrames, uint32_t scanBytes)
    {
        if (codeEnd == 0u)
        {
            codeStart = kDefaultCodeStart;
            codeEnd = kRamSize;
        }
        const auto isCallReturn = [&](uint32_t address)
        {
            if (address < codeStart + 8u || address >= codeEnd || (address & 3u) != 0u || address >= kRamSize)
                return false;
            const uint32_t call = readU32(rdram, address - 8u);
            const bool jal = (call >> 26) == 0x03u;
            const bool jalr = (call >> 26) == 0u && (call & 0x3Fu) == 0x09u;
            return jal || jalr;
        };
        std::vector<uint32_t> found;
        for (uint32_t offset = 0; offset < scanBytes && found.size() < maxFrames; offset += 4u)
        {
            const uint32_t address = (sp & 0x1FFFFFFFu) + offset;
            if (address + 4u > kRamSize)
                break;
            const uint32_t value = readU32(rdram, address);
            if (isCallReturn(value))
                found.push_back(value);
        }
        return found;
    }

    void GuestProfile::sample(int runningThread, uint32_t pc)
    {
        ++m_samples;
        ++m_threads[runningThread];
        ++m_buckets[pc & ~0x3Fu];
    }

    std::string GuestProfile::report() const
    {
        char text[64];
        std::string out;
        std::snprintf(text, sizeof(text), "samples=%u threads:", m_samples);
        out += text;
        for (const auto &[id, count] : m_threads)
        {
            std::snprintf(text, sizeof(text), " %d=%.0f%%", id, 100.0 * count / m_samples);
            out += text;
        }
        std::vector<std::pair<uint32_t, uint32_t>> sorted(m_buckets.begin(), m_buckets.end());
        std::stable_sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        out += " top:";
        for (size_t i = 0; i < sorted.size() && i < 16; ++i)
        {
            std::snprintf(text, sizeof(text), " 0x%X=%.1f%%", sorted[i].first, 100.0 * sorted[i].second / m_samples);
            out += text;
        }
        return out;
    }

    void GuestProfile::clear()
    {
        m_buckets.clear();
        m_threads.clear();
        m_samples = 0;
    }

    void printGsDisplay(PS2Runtime *runtime)
    {
        const GSRegisters &gs = runtime->memory().gs();
        std::fprintf(stderr,
                     "[ps2x-gs] pmode=0x%llX smode2=0x%llX dispfb1=0x%llX display1=0x%llX dispfb2=0x%llX display2=0x%llX bgcolor=0x%llX\n",
                     static_cast<unsigned long long>(gs.pmode), static_cast<unsigned long long>(gs.smode2),
                     static_cast<unsigned long long>(gs.dispfb1), static_cast<unsigned long long>(gs.display1),
                     static_cast<unsigned long long>(gs.dispfb2), static_cast<unsigned long long>(gs.display2),
                     static_cast<unsigned long long>(gs.bgcolor));
    }

    namespace
    {
        void printGuestBacktrace(const uint8_t *rdram, uint32_t ra, uint32_t sp)
        {
            std::fprintf(stderr, "    ra=0x%08X sp=0x%08X frames:", ra, sp);
            for (const uint32_t value : findCallReturns(rdram, sp, g_codeStart, g_codeEnd))
                std::fprintf(stderr, " 0x%08X", value);
            std::fprintf(stderr, "\n");
        }

        void printWatches(const uint8_t *rdram)
        {
            for (const WatchRange &watch : g_watches)
            {
                uint32_t base = watch.address;
                if (watch.indirect)
                    base = readU32(rdram, base);
                std::fprintf(stderr, "[ps2x-watch] %s0x%08X (0x%08X):", watch.indirect ? "*" : "", watch.address, base);
                if (base >= 0x02000000u)
                    base = 0;
                for (uint32_t w = 0; w < watch.words; ++w)
                    std::fprintf(stderr, " %08X", readU32(rdram, base + 4 * w));
                std::fprintf(stderr, "\n");
            }
        }
    }

    void printThreads(PS2Runtime *runtime, const char *unit, uint32_t stamp)
    {
        const EeKernelSnapshot snapshot = runtime->eeScheduler().snapshot();
        std::fprintf(stderr, "[ps2x-threads] at %s %u:", unit, stamp);
        for (const EeThreadSnapshot &thread : snapshot.threads)
        {
            std::fprintf(stderr, " [id=%d st=%d wait=%d/%d pc=0x%08X prio=%d wake=%u]", thread.id,
                         static_cast<int>(thread.status), static_cast<int>(thread.waitReason), thread.waitId,
                         thread.pc, thread.currentPriority, thread.wakeupCount);
        }
        std::fprintf(stderr, "\n");
        const uint8_t *rdram = runtime->memory().getRDRAM();
        for (const EeThreadSnapshot &thread : snapshot.threads)
        {
            if (thread.status == EeThreadStatus::Waiting || thread.status == EeThreadStatus::Ready ||
                thread.status == EeThreadStatus::Running)
            {
                std::fprintf(stderr, "[ps2x-threads]   id=%d", thread.id);
                printGuestBacktrace(rdram, thread.ra, thread.sp);
            }
        }
    }

    namespace
    {
        // A traced function is entered again when it resumes after a blocking stub (pc != address); those entries are
        // counted separately.
        constexpr size_t kMaxTracedCalls = 32;
        struct TracedCall
        {
            uint32_t address = 0;
            PS2Runtime::RecompiledFunction original = nullptr;
            uint32_t calls = 0;
            uint32_t resumes = 0;
            uint64_t nanos = 0; // host time inside (inclusive; calls that block do not return and are not timed)
            std::unordered_map<uint32_t, uint32_t> callers; // return addresses since the last summary
        };
        TracedCall g_tracedCalls[kMaxTracedCalls];
        size_t g_tracedCallCount = 0;
        uint32_t g_traceSummaryInterval = 3000;
        bool g_traceStrings = false;
        std::chrono::steady_clock::time_point g_traceStart;

        void tracedCallEntry(size_t index, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            TracedCall &entry = g_tracedCalls[index];
            if (ctx->pc != entry.address)
            {
                ++entry.resumes;
            }
            else
            {
                ++entry.calls;
                ++entry.callers[getRegU32(ctx, 31)];
                if (entry.calls <= 8u && g_traceStrings)
                {
                    const uint32_t a0 = getRegU32(ctx, 4);
                    std::fprintf(stderr, "[ps2x-calls] 0x%08X #%u a0 bytes:", entry.address, entry.calls);
                    if (a0 != 0u && (a0 & 0x1FFFFFFFu) + 40u < 0x02000000u)
                    {
                        for (uint32_t i = 0; i < 40u; ++i)
                            std::fprintf(stderr, " %02X", rdram[(a0 & 0x1FFFFFFFu) + i]);
                        std::fprintf(stderr, " |");
                        for (uint32_t i = 0; i < 40u; ++i)
                        {
                            const uint8_t byte = rdram[(a0 & 0x1FFFFFFFu) + i];
                            std::fputc((byte >= 32u && byte < 127u) ? static_cast<int>(byte) : '.', stderr);
                        }
                    }
                    std::fputc(10, stderr);
                }
                if (entry.calls <= 8u)
                {
                    std::fprintf(stderr, "[ps2x-calls] 0x%08X #%u a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X ra=0x%08X\n",
                                 entry.address, entry.calls, getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6),
                                 getRegU32(ctx, 7), getRegU32(ctx, 31));
                }
                if (index == 0 && (entry.calls % g_traceSummaryInterval) == 0u)
                {
                    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_traceStart).count();
                    std::fprintf(stderr, "[ps2x-calls] t=%.1fs counts:", seconds);
                    for (size_t i = 0; i < g_tracedCallCount; ++i)
                    {
                        const TracedCall &traced = g_tracedCalls[i];
                        const double averageMicros = traced.calls ? static_cast<double>(traced.nanos) / traced.calls / 1000.0 : 0.0;
                        std::fprintf(stderr, " 0x%X=%u/%u(%.1fus)", traced.address, traced.calls, traced.resumes, averageMicros);
                    }
                    std::fprintf(stderr, "\n");
                    printWatches(rdram);
                    for (size_t i = 0; i < g_tracedCallCount; ++i)
                    {
                        TracedCall &traced = g_tracedCalls[i];
                        std::vector<std::pair<uint32_t, uint32_t>> ranked(traced.callers.begin(), traced.callers.end());
                        std::sort(ranked.begin(), ranked.end(),
                                  [](const auto &a, const auto &b) { return a.second > b.second; });
                        std::fprintf(stderr, "[ps2x-calls] callers of 0x%X:", traced.address);
                        for (size_t k = 0; k < ranked.size() && k < 6u; ++k)
                            std::fprintf(stderr, " 0x%08X x%u", ranked[k].first, ranked[k].second);
                        std::fprintf(stderr, "\n");
                        traced.callers.clear();
                    }
                    printThreads(runtime, "call", entry.calls);
                    printGsDisplay(runtime);
                }
            }
            const auto start = std::chrono::steady_clock::now();
            entry.original(rdram, ctx, runtime);
            entry.nanos += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        }

        template <size_t Index>
        void tracedCallThunk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            tracedCallEntry(Index, rdram, ctx, runtime);
        }

        template <size_t... Indices>
        constexpr std::array<PS2Runtime::RecompiledFunction, sizeof...(Indices)> makeTracedCallThunks(std::index_sequence<Indices...>)
        {
            return {&tracedCallThunk<Indices>...};
        }

        void installCallTrace(PS2Runtime &runtime)
        {
            const char *list = std::getenv("PS2X_TRACE_CALLS");
            if (!list || !*list)
                return;
            if (const char *strings = std::getenv("PS2X_TRACE_STRINGS"))
                g_traceStrings = *strings && *strings != '0';
            if (const char *interval = std::getenv("PS2X_TRACE_SUMMARY"))
                g_traceSummaryInterval = std::max(1u, static_cast<uint32_t>(std::strtoul(interval, nullptr, 10)));
            g_traceStart = std::chrono::steady_clock::now();
            static const auto thunks = makeTracedCallThunks(std::make_index_sequence<kMaxTracedCalls>{});
            for (const uint32_t address : parseAddressList(list, kMaxTracedCalls))
            {
                if (g_tracedCallCount >= kMaxTracedCalls)
                    break;
                TracedCall &entry = g_tracedCalls[g_tracedCallCount];
                entry.address = address;
                entry.original = runtime.lookupFunction(entry.address);
                if (!entry.original || !runtime.replaceFunction(entry.address, thunks[g_tracedCallCount]))
                {
                    std::fprintf(stderr, "[ps2x-calls] cannot trace 0x%08X\n", entry.address);
                    continue;
                }
                ++g_tracedCallCount;
            }
            std::fprintf(stderr, "[ps2x-calls] tracing %u functions\n", static_cast<unsigned>(g_tracedCallCount));
        }

        std::atomic<bool> g_profilerStop{false};
        uint64_t g_lastIopInstructions = 0;
        PS2Runtime *g_profiledRuntime = nullptr;

        void profilerLoop(PS2Runtime *runtime)
        {
            GuestProfile profile;
            auto lastReport = std::chrono::steady_clock::now();
            while (!g_profilerStop.load(std::memory_order_relaxed))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                const EeKernelSnapshot snapshot = runtime->eeScheduler().snapshot();
                const int running = snapshot.runningThreadId;
                for (const EeThreadSnapshot &thread : snapshot.threads)
                {
                    if (thread.id == running)
                    {
                        profile.sample(running, thread.pc);
                        break;
                    }
                }
                const auto now = std::chrono::steady_clock::now();
                if (now - lastReport < std::chrono::seconds(10))
                    continue;
                lastReport = now;
                const ps2x::iop::DebugSnapshot iop = runtime->iopDebugSnapshot();
                std::fprintf(stderr, "[ps2x-prof] iop: %.1f M instructions/s, %u threads, %u rpc servers\n",
                             (iop.emulatorInstructions - g_lastIopInstructions) / 10.0e6, iop.emulatorThreads, iop.emulatorRpcServers);
                g_lastIopInstructions = iop.emulatorInstructions;
                if (profile.samples() != 0u)
                    std::fprintf(stderr, "[ps2x-prof] %s\n", profile.report().c_str());
                profile.clear();
            }
        }

#if defined(_WIN32)
        struct HostSample
        {
            uint64_t leaf = 0;
            uint64_t inclusive = 0;
        };

        std::string hostSymbol(HANDLE process, uint64_t address)
        {
            alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256];
            SYMBOL_INFO *symbol = reinterpret_cast<SYMBOL_INFO *>(buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 255;
            DWORD64 displacement = 0;
            if (SymFromAddr(process, address, &displacement, symbol))
            {
                // Outside the runner the name is the nearest export, which can be far from the real function: the
                // module tells where the time really is.
                IMAGEHLP_MODULE64 module{};
                module.SizeOfStruct = sizeof(module);
                if (SymGetModuleInfo64(process, address, &module) && _stricmp(module.ModuleName, "ps2EntryRunner") != 0)
                    return std::string(module.ModuleName) + "!" + symbol->Name;
                return std::string(symbol->Name);
            }
            char fallback[32];
            std::snprintf(fallback, sizeof(fallback), "0x%llX", static_cast<unsigned long long>(address));
            return fallback;
        }

        HANDLE findGameThread()
        {
            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snapshot == INVALID_HANDLE_VALUE)
                return nullptr;
            THREADENTRY32 entry{};
            entry.dwSize = sizeof(entry);
            HANDLE found = nullptr;
            const DWORD self = GetCurrentProcessId();
            for (BOOL ok = Thread32First(snapshot, &entry); ok && !found; ok = Thread32Next(snapshot, &entry))
            {
                if (entry.th32OwnerProcessID != self)
                    continue;
                HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
                if (!thread)
                    continue;
                PWSTR description = nullptr;
                if (SUCCEEDED(GetThreadDescription(thread, &description)) && description)
                {
                    // PS2X_PROFILE_THREAD=<name> samples another named thread (GsThread, Vif1Thread, WindowThread, ...)
                    std::wstring wanted = L"GameThread";
                    if (const char *name = std::getenv("PS2X_PROFILE_THREAD"); name && *name)
                        wanted.assign(name, name + std::strlen(name));
                    if (wanted == description)
                        found = thread;
                    LocalFree(description);
                }
                if (!found)
                    CloseHandle(thread);
            }
            CloseHandle(snapshot);
            return found;
        }

        // How many functions a report lists: enough for the leaf list to add up to most of the samples, so that the
        // time can be split by subsystem (the game's code, the IOP, the GS, the scheduler).
        constexpr size_t kHostProfileLeafEntries = 70;
        constexpr size_t kHostProfileInclusiveEntries = 60;

        void hostProfilerLoop()
        {
            HANDLE process = GetCurrentProcess();
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            SymInitialize(process, nullptr, TRUE);
            HANDLE thread = nullptr;
            while (!thread && !g_profilerStop.load(std::memory_order_relaxed))
            {
                thread = findGameThread();
                if (!thread)
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            std::fprintf(stderr, "[ps2x-hostprof] game thread found, sampling every 2 ms\n");
            std::unordered_map<uint64_t, HostSample> samples;
            // For a leaf outside the runner (the C runtime's memcpy, the system's heap), the runner function that
            // called it: the first frame inside the runner.
            std::map<std::pair<uint64_t, uint64_t>, uint64_t> outsideCallers; // the runner frame and its caller
            const DWORD64 runnerBase = SymGetModuleBase64(process, reinterpret_cast<DWORD64>(&hostProfilerLoop));
            uint64_t total = 0;
            auto lastReport = std::chrono::steady_clock::now();
            while (!g_profilerStop.load(std::memory_order_relaxed))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                if (SuspendThread(thread) == static_cast<DWORD>(-1))
                    continue;
                CONTEXT context{};
                context.ContextFlags = CONTEXT_FULL;
                uint64_t frames[24];
                size_t frameCount = 0;
                if (GetThreadContext(thread, &context))
                {
                    // Walked with the unwind tables only: nothing here takes a lock or allocates while the game thread
                    // is suspended (dbghelp's StackWalk64 did, and froze the game when the thread held the heap lock).
                    while (frameCount < 24 && context.Rip != 0)
                    {
                        frames[frameCount++] = context.Rip;
                        DWORD64 imageBase = 0;
                        PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
                        if (!function)
                        {
                            context.Rip = *reinterpret_cast<const DWORD64 *>(context.Rsp); // a leaf: its return address
                            context.Rsp += 8;
                        }
                        else
                        {
                            void *handlerData = nullptr;
                            DWORD64 establisher = 0;
                            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, function, &context, &handlerData,
                                             &establisher, nullptr);
                        }
                    }
                }
                ResumeThread(thread);
                if (frameCount == 0)
                    continue;
                ++total;
                if (SymGetModuleBase64(process, frames[0]) != runnerBase)
                {
                    for (size_t i = 1; i < frameCount; ++i)
                    {
                        if (SymGetModuleBase64(process, frames[i]) == runnerBase)
                        {
                            ++outsideCallers[{frames[i], i + 1 < frameCount ? frames[i + 1] : 0u}];
                            break;
                        }
                    }
                }
                std::unordered_map<uint64_t, bool> seen;
                for (size_t i = 0; i < frameCount; ++i)
                {
                    HostSample &sample = samples[frames[i]];
                    if (i == 0)
                        ++sample.leaf;
                    if (!seen[frames[i]])
                    {
                        seen[frames[i]] = true;
                        ++sample.inclusive;
                    }
                }
                const auto now = std::chrono::steady_clock::now();
                if (now - lastReport < std::chrono::seconds(10))
                    continue;
                lastReport = now;
                if (g_profiledRuntime)
                {
                    const ps2x::iop::DebugSnapshot iop = g_profiledRuntime->iopDebugSnapshot();
                    std::fprintf(stderr, "[ps2x-hostprof] iop: %.1f M instructions/s, %u threads\n",
                                 (iop.emulatorInstructions - g_lastIopInstructions) / 10.0e6, iop.emulatorThreads);
                    g_lastIopInstructions = iop.emulatorInstructions;
                }
                // Aggregate by symbol so that the many return addresses inside one function add up.
                std::unordered_map<std::string, HostSample> bySymbol;
                for (const auto &[address, sample] : samples)
                {
                    HostSample &aggregate = bySymbol[hostSymbol(process, address)];
                    aggregate.leaf += sample.leaf;
                    aggregate.inclusive += sample.inclusive;
                }
                std::vector<std::pair<std::string, HostSample>> sorted(bySymbol.begin(), bySymbol.end());
                std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second.leaf > b.second.leaf; });
                std::fprintf(stderr, "[ps2x-hostprof] %llu samples, by leaf:", static_cast<unsigned long long>(total));
                for (size_t i = 0; i < sorted.size() && i < kHostProfileLeafEntries; ++i)
                    std::fprintf(stderr, " %s=%.1f%%", sorted[i].first.c_str(), 100.0 * sorted[i].second.leaf / total);
                std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second.inclusive > b.second.inclusive; });
                std::fprintf(stderr, "\n[ps2x-hostprof] by inclusive:");
                for (size_t i = 0; i < sorted.size() && i < kHostProfileInclusiveEntries; ++i)
                    std::fprintf(stderr, " %s=%.1f%%", sorted[i].first.c_str(), 100.0 * sorted[i].second.inclusive / total);
                std::fprintf(stderr, "\n");
                std::unordered_map<std::string, uint64_t> callersBySymbol;
                for (const auto &[pair, count] : outsideCallers)
                    callersBySymbol[hostSymbol(process, pair.first) + " <- " + hostSymbol(process, pair.second)] += count;
                std::vector<std::pair<std::string, uint64_t>> callers(callersBySymbol.begin(), callersBySymbol.end());
                std::sort(callers.begin(), callers.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                std::fprintf(stderr, "[ps2x-hostprof] callers of the leaves outside the runner:");
                for (size_t i = 0; i < callers.size() && i < 25; ++i)
                    std::fprintf(stderr, " %s=%.1f%%", callers[i].first.c_str(), 100.0 * callers[i].second / total);
                std::fprintf(stderr, "\n");
                outsideCallers.clear();
                samples.clear();
                total = 0;
            }
            CloseHandle(thread);
        }
#endif

        void startProfiler(PS2Runtime &runtime)
        {
            const char *flag = std::getenv("PS2X_PROFILE");
            if (!flag || !*flag || *flag == '0')
                return;
            g_profiledRuntime = &runtime;
#if defined(_WIN32)
            if (std::strcmp(flag, "host") == 0)
            {
                std::thread(hostProfilerLoop).detach();
                return;
            }
#endif
            std::thread(profilerLoop, &runtime).detach();
            std::fprintf(stderr, "[ps2x-prof] sampling the running guest thread every millisecond\n");
        }
    }

    void install(PS2Runtime &runtime)
    {
        g_watches = parseWatchList(std::getenv("PS2X_TRACE_WATCH"));
        installCallTrace(runtime);
        startProfiler(runtime);
    }
}
