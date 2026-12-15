// VU0 microprograms translated ahead of time (ps2xVuTranslator, VU0 mode) in place of upstream's interpreter.
//
// The game's VU0 microprograms (VCALLMS) are short and frequent: about 22,000 launches a second in the first level,
// 14 per cent of the game thread in the interpreter. vu1gen translates the game's VU0 image at build time into the
// same generated library as the VU1 programs; this file installs the runtime's VU0 handler (patches/0054) and runs a
// launch with the translated program when the micro memory is the translated image and the entry is one of its
// entries; everything else stays with the interpreter.
//
//   PS2X_VU0=0          upstream's interpreter for every launch (no handler installed)
//   PS2X_VU0=1          the translated programs (the default)
//   PS2X_VU0=verify     the interpreter runs every launch on the real state; each launch the translation handles
//                       also runs on a copy and the results are compared: the compared fields of VU1State (as for
//                       VU1: MAC and status are not, see below) and the 4 KB of data memory. [ps2x-vu0] lines report
//                       the differences.
//   PS2X_VU0=verify:<n> the translated programs run the game; every n-th launch is also run by a second interpreter on
//                       a copy of its input and compared the same way.
//   PS2X_VU0_STATS=1    (diagnostic) with PS2X_VU0=1: a [ps2x-vu0] line every 10 s with the launches translated and
//                       interpreted. The verify modes always print their counts.
//
// MAC and status flags: the translation does not produce the ones a launch leaves (the translator's PROGRESS.md in the game repository). The EE
// never reads them after a microprogram: the game's code never reads the status register with CFC2, and each of its
// CFC2 reads of the MAC (VI17) and clip (VI18) registers comes a few instructions after a VU0 macro instruction that
// rewrites them (checked over the whole ELF on 2026-12-05, docs/MKSM.md).
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"

#include "vu1n_api.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

// A named namespace: the runner compiles the override module in unity batches with vu1_runtime.cpp.
namespace ps2x_vu0
{
    enum class Vu0Mode
    {
        Translated,
        Verify,
    };

    struct Vu0Stats
    {
        uint64_t translated = 0;
        uint64_t interpreted = 0;   // unknown micro memory or an entry the translation does not handle
        uint64_t unknownTarget = 0; // given back at an indirect jump, then interpreted
        uint64_t verified = 0;
        uint64_t differences = 0;
    };

    struct Vu0Glue
    {
        Vu0Mode mode = Vu0Mode::Translated;
        uint32_t sampleEvery = 0; // verify:<n>
        uint32_t sampleCountdown = 0;
        bool statsLines = false;

        uint64_t generation = ~0ull;
        const Vu0nProgram *program = nullptr;
        std::vector<const Vu0nProgram *> announced;
        std::vector<uint64_t> unknownImages;
        // PS2X_VU0_IMAGE_DIR=<folder>: each micro memory that is not a translated image is saved there as
        // vu0_<hash>.bin (4 KB), and the VCALLMS entries launched in it are logged once each, the material of a new
        // entry in config/vu0_images.txt.
        std::string imageDir;
        uint64_t unknownHash = 0; // the current micro memory's hash while it is not a translated image
        std::vector<std::pair<uint64_t, uint32_t>> loggedEntries;

        std::unique_ptr<VU1Interpreter> checker; // the second interpreter of verify:<n>
        std::unique_ptr<VU1State> snapshot = std::make_unique<VU1State>();
        std::vector<uint8_t> snapshotData = std::vector<uint8_t>(PS2_VU0_DATA_SIZE);
        std::vector<uint8_t> copyData = std::vector<uint8_t>(PS2_VU0_DATA_SIZE);
        uint32_t reportedDifferences = 0;

        Vu0Stats stats;
        Vu0Stats reported;
        std::chrono::steady_clock::time_point lastReport{};
    };

    Vu0Glue g_vu0;

    uint64_t imageHash(const uint8_t *bytes, size_t size)
    {
        // The hash of ps2xVuTranslator/src/images.cpp (imageHash): FNV-1a 64 with the offset basis 1469598103934665603.
        uint64_t hash = 1469598103934665603ull;
        for (size_t index = 0; index < size; ++index)
        {
            hash ^= bytes[index];
            hash *= 1099511628211ull;
        }
        return hash;
    }

    // The translated program for the micro memory, looked up again only after an upload changed it (the game
    // uploads the same code again hundreds of times a second: the lookup compares 4 KB).
    const Vu0nProgram *currentProgram(PS2Memory &memory)
    {
        const uint64_t generation = memory.getVU0CodeGeneration();
        if (generation == g_vu0.generation)
            return g_vu0.program;
        g_vu0.generation = generation;
        const Vu0nProgram *program = vu0nFindProgram(memory.getVU0Code());
        g_vu0.program = program;
        if (program)
        {
            for (const Vu0nProgram *seen : g_vu0.announced)
            {
                if (seen == program)
                    return program;
            }
            g_vu0.announced.push_back(program);
            std::fprintf(stderr, "[ps2x-vu0] micro memory %016llX: %s\n",
                         static_cast<unsigned long long>(imageHash(memory.getVU0Code(), PS2_VU0_CODE_SIZE)), program->name);
        }
        else if (g_vu0.unknownImages.size() < 16u)
        {
            const uint64_t hash = imageHash(memory.getVU0Code(), PS2_VU0_CODE_SIZE);
            for (uint64_t seen : g_vu0.unknownImages)
            {
                if (seen == hash)
                    return program;
            }
            g_vu0.unknownImages.push_back(hash);
            std::fprintf(stderr, "[ps2x-vu0] micro memory %016llX: not a translated image, interpreted\n",
                         static_cast<unsigned long long>(hash));
            if (!g_vu0.imageDir.empty())
            {
                char name[64];
                std::snprintf(name, sizeof(name), "/vu0_%016llX.bin", static_cast<unsigned long long>(hash));
                if (FILE *file = std::fopen((g_vu0.imageDir + name).c_str(), "wb"))
                {
                    std::fwrite(memory.getVU0Code(), 1, PS2_VU0_CODE_SIZE, file);
                    std::fclose(file);
                }
            }
        }
        if (!program && !g_vu0.imageDir.empty())
            g_vu0.unknownHash = imageHash(memory.getVU0Code(), PS2_VU0_CODE_SIZE);
        return program;
    }

    // What execute() does to the state before it runs (the runtime has already reset it and loaded the context).
    void prepare(VU1State &state, uint32_t entryPc)
    {
        state.pc = entryPc;
        state.ebit = false;
        state.haltAfterDelaySlot = false;
        state.stoppedByD = false;
        state.stoppedByT = false;
        state.top = 0u;
        state.branchPending = false;
        state.branchTarget = 0u;
        state.branchDelay = 0u;
        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
    }

    // The upstream interpreter's launch, as PS2Runtime::executeVU0Microprogram runs it.
    void interpret(VU1Interpreter &interpreter, PS2Runtime &runtime, uint8_t *data, uint32_t startPC, uint32_t itop)
    {
        PS2Memory &memory = runtime.memory();
        interpreter.execute(memory.getVU0Code(), PS2_VU0_CODE_SIZE, data, PS2_VU0_DATA_SIZE, runtime.gs(), &memory,
                            startPC, 0u, itop, 4096);
    }

    // The first compared field that differs (the fields copied back to the EE but MAC and status), or empty.
    std::string firstDifference(const VU1State &oracle, const VU1State &translated)
    {
        char text[160];
        for (uint32_t reg = 1; reg < 32u; ++reg)
        {
            for (uint32_t lane = 0; lane < 4u; ++lane)
            {
                uint32_t a, b;
                std::memcpy(&a, &oracle.vf[reg][lane], 4u);
                std::memcpy(&b, &translated.vf[reg][lane], 4u);
                if (a != b)
                {
                    std::snprintf(text, sizeof(text), "vf%02u.%c: interpreter %08X, translation %08X", reg, "xyzw"[lane], a, b);
                    return text;
                }
            }
        }
        for (uint32_t reg = 1; reg < 16u; ++reg)
        {
            if (oracle.vi[reg] != translated.vi[reg])
            {
                std::snprintf(text, sizeof(text), "vi%02u: interpreter %d, translation %d", reg, oracle.vi[reg], translated.vi[reg]);
                return text;
            }
        }
        const struct
        {
            const char *name;
            const void *a;
            const void *b;
            size_t size;
        } fields[] = {
            {"acc", oracle.acc, translated.acc, sizeof(oracle.acc)},
            {"q", &oracle.q, &translated.q, 4u},
            {"p", &oracle.p, &translated.p, 4u},
            {"i", &oracle.i, &translated.i, 4u},
            {"r", &oracle.r, &translated.r, 4u},
            {"pc", &oracle.pc, &translated.pc, 4u},
            {"clip", &oracle.clip, &translated.clip, 4u},
            {"itop", &oracle.itop, &translated.itop, 4u},
        };
        for (const auto &field : fields)
        {
            if (std::memcmp(field.a, field.b, field.size) != 0)
            {
                std::snprintf(text, sizeof(text), "%s", field.name);
                return text;
            }
        }
        if (oracle.stoppedByD != translated.stoppedByD || oracle.stoppedByT != translated.stoppedByT)
            return "stoppedByD/T";
        return {};
    }

    std::string describeDifference(const VU1State &oracle, const uint8_t *oracleData, const VU1State &translated,
                                   const uint8_t *translatedData)
    {
        std::string difference = firstDifference(oracle, translated);
        if (!difference.empty())
            return difference;
        for (uint32_t offset = 0; offset < PS2_VU0_DATA_SIZE; offset += 4u)
        {
            if (std::memcmp(oracleData + offset, translatedData + offset, 4u) != 0)
            {
                char text[96];
                std::snprintf(text, sizeof(text), "data memory at 0x%03X", offset);
                return text;
            }
        }
        return {};
    }

    void noteDifference(const Vu0nProgram &program, uint32_t entryPc, const std::string &difference)
    {
        ++g_vu0.stats.differences;
        if (g_vu0.reportedDifferences < 20u)
        {
            ++g_vu0.reportedDifferences;
            std::fprintf(stderr, "[ps2x-vu0] DIFFERENCE %s entry 0x%04X: %s\n", program.name, entryPc, difference.c_str());
        }
    }

    void report()
    {
        if (g_vu0.mode != Vu0Mode::Verify && g_vu0.sampleEvery == 0u && !g_vu0.statsLines)
            return;
        const auto now = std::chrono::steady_clock::now();
        if (g_vu0.lastReport.time_since_epoch().count() == 0)
        {
            g_vu0.lastReport = now;
            return;
        }
        if (now - g_vu0.lastReport < std::chrono::seconds(10))
            return;
        g_vu0.lastReport = now;
        const Vu0Stats &s = g_vu0.stats;
        Vu0Stats &r = g_vu0.reported;
        std::fprintf(stderr, "[ps2x-vu0] last 10 s: %llu launches translated, %llu verified, %llu differ, %llu interpreted, %llu given back (total %llu verified, %llu differ)\n",
                     static_cast<unsigned long long>(s.translated - r.translated),
                     static_cast<unsigned long long>(s.verified - r.verified),
                     static_cast<unsigned long long>(s.differences - r.differences),
                     static_cast<unsigned long long>(s.interpreted - r.interpreted),
                     static_cast<unsigned long long>(s.unknownTarget - r.unknownTarget),
                     static_cast<unsigned long long>(s.verified), static_cast<unsigned long long>(s.differences));
        r = s;
    }

    // PS2X_VU0=verify: the interpreter on the real state, the translation on a copy, compared.
    bool verify(PS2Runtime &runtime, VU1State &state, const Vu0nProgram &program, uint32_t startPC, uint32_t entryPc)
    {
        uint8_t *data = runtime.memory().getVU0Data();
        VU1State translated = state;
        std::memcpy(g_vu0.copyData.data(), data, PS2_VU0_DATA_SIZE);
        interpret(runtime.vu0(), runtime, data, startPC, state.itop); // state is runtime.vu0().state()
        prepare(translated, entryPc);
        const Vu1nStatus status = vu0nRun(program, translated, g_vu0.copyData.data(), entryPc);
        if (status == Vu1nStatus::Done)
        {
            ++g_vu0.stats.verified;
            const std::string difference = describeDifference(state, data, translated, g_vu0.copyData.data());
            if (!difference.empty())
                noteDifference(program, entryPc, difference);
        }
        else
        {
            ++g_vu0.stats.unknownTarget;
        }
        return true; // the interpreter has run the launch
    }

    // verify:<n>: a second interpreter runs the launch from a copy of the translation's input.
    void verifySampled(PS2Runtime &runtime, const VU1State &input, const uint8_t *inputData, const VU1State &translated,
                       const uint8_t *translatedData, const Vu0nProgram &program, uint32_t startPC, uint32_t entryPc)
    {
        if (!g_vu0.checker)
            g_vu0.checker = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU0);
        VU1Interpreter &checker = *g_vu0.checker;
        checker.reset();
        checker.state() = input;
        std::vector<uint8_t> data(inputData, inputData + PS2_VU0_DATA_SIZE);
        interpret(checker, runtime, data.data(), startPC, input.itop);
        ++g_vu0.stats.verified;
        const std::string difference = describeDifference(checker.state(), data.data(), translated, translatedData);
        if (!difference.empty())
            noteDifference(program, entryPc, difference);
    }

    bool handleLaunch(PS2Runtime &runtime, VU1State &state, uint32_t startPC, void *)
    {
        report();
        PS2Memory &memory = runtime.memory();
        const uint32_t entryPc = startPC & 0x0FFFu;
        const Vu0nProgram *program = currentProgram(memory);
        if (!program || !program->handles(entryPc))
        {
            ++g_vu0.stats.interpreted;
            if (!g_vu0.imageDir.empty() && g_vu0.loggedEntries.size() < 256u)
            {
                const std::pair<uint64_t, uint32_t> key(program ? 0u : g_vu0.unknownHash, entryPc);
                if (std::find(g_vu0.loggedEntries.begin(), g_vu0.loggedEntries.end(), key) == g_vu0.loggedEntries.end())
                {
                    g_vu0.loggedEntries.push_back(key);
                    std::fprintf(stderr, "[ps2x-vu0] interpreted entry 0x%04X in %s %016llX\n", entryPc,
                                 program ? "translated image" : "micro memory",
                                 static_cast<unsigned long long>(key.first));
                }
            }
            return false;
        }
        if (g_vu0.mode == Vu0Mode::Verify)
            return verify(runtime, state, *program, startPC, entryPc);

        uint8_t *data = memory.getVU0Data();
        bool sample = false;
        if (g_vu0.sampleEvery != 0u && --g_vu0.sampleCountdown == 0u)
        {
            g_vu0.sampleCountdown = g_vu0.sampleEvery;
            sample = true;
        }
        const bool keepInput = sample || program->needsSnapshot(entryPc);
        if (keepInput)
        {
            *g_vu0.snapshot = state;
            std::memcpy(g_vu0.snapshotData.data(), data, PS2_VU0_DATA_SIZE);
        }
        prepare(state, entryPc);
        const Vu1nStatus status = vu0nRun(*program, state, data, entryPc);
        if (status != Vu1nStatus::Done)
        {
            // An indirect jump left the translated targets: back to the input, and the interpreter runs it.
            if (status == Vu1nStatus::UnknownTarget && keepInput)
            {
                state = *g_vu0.snapshot;
                std::memcpy(data, g_vu0.snapshotData.data(), PS2_VU0_DATA_SIZE);
            }
            ++g_vu0.stats.unknownTarget;
            return false;
        }
        ++g_vu0.stats.translated;
        if (sample)
            verifySampled(runtime, *g_vu0.snapshot, g_vu0.snapshotData.data(), state, data, *program, startPC, entryPc);
        return true;
    }
}

void ps2xInstallVu0(PS2Runtime &runtime)
{
    using namespace ps2x_vu0;
    size_t count = 0;
    const Vu0nProgram *programs = vu0nPrograms(count);
    const char *setting = std::getenv("PS2X_VU0");
    const std::string value = setting ? setting : "1";
    if (value == "0" || count == 0u)
    {
        std::fprintf(stderr, "[ps2x-vu0] VU0 interpreted (%s)\n", count == 0u ? "no translated program in this build" : "PS2X_VU0=0");
        return;
    }
    if (value == "verify")
        g_vu0.mode = Vu0Mode::Verify;
    else if (value.compare(0u, 7u, "verify:") == 0)
    {
        const long every = std::strtol(value.c_str() + 7, nullptr, 10);
        g_vu0.sampleEvery = every > 0 ? static_cast<uint32_t>(every) : 1u;
        g_vu0.sampleCountdown = g_vu0.sampleEvery;
    }
    if (const char *imageDir = std::getenv("PS2X_VU0_IMAGE_DIR"))
        g_vu0.imageDir = imageDir;
    const char *statsSetting = std::getenv("PS2X_VU0_STATS");
    g_vu0.statsLines = statsSetting && *statsSetting && *statsSetting != '0';
    std::string names;
    for (size_t index = 0; index < count; ++index)
        names += (index ? ", " : "") + std::string(programs[index].name);
    runtime.setVu0MicroprogramHandler(handleLaunch, nullptr);
    std::fprintf(stderr, "[ps2x-vu0] VU0 programs translated: %s (%s; PS2X_VU0=0 interprets, PS2X_VU0=verify compares)\n",
                 names.c_str(), g_vu0.mode == Vu0Mode::Verify ? "verify" : g_vu0.sampleEvery ? "sampled verify" : "translated");
}
