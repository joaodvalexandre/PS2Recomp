#include "vu0.h"

#include "launch.h"
#include "oracle.h"

#include "images.h"
#include "vu_decode.h"
#include "vu_flow.h"
#include "vu1n_api.h"

#include "ps2_log.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace vu1diff
{
    namespace
    {
        constexpr uint32_t kVu0Code = 0x1000u;
        constexpr uint32_t kVu0Data = 0x1000u;
        constexpr uint32_t kVu0Budget = 4096u; // what PS2Runtime::executeVU0Microprogram gives a launch

        // splitmix64: the same launches on every run for a seed, entry and index.
        struct Random
        {
            uint64_t state;

            explicit Random(uint64_t seed) : state(seed) {}

            uint64_t next()
            {
                uint64_t z = (state += 0x9E3779B97F4A7C15ull);
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
                z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
                return z ^ (z >> 31);
            }

            uint32_t below(uint32_t bound) { return static_cast<uint32_t>(next() % bound); }
            uint32_t bits32() { return static_cast<uint32_t>(next()); }
        };

        // Words the arithmetic treats specially: zeros, denormals, exponent 255 (infinities and NaNs, which the VU
        // reads as the largest normal), the extremes of the normal range, values near the bounds of the fast
        // helpers (2^-70, 2^64), small constants.
        constexpr uint32_t kSpecialWords[] = {
            0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFFFFFFFu,
            0x7F7FFFFFu, 0xFF7FFFFFu, 0x00800000u, 0x80800000u, 0x3F800000u, 0xBF800000u, 0x1C800000u, 0x5F800000u,
            0x3F000000u, 0x4B000000u, 0x7F000000u, 0x01000000u, 0x3F7FFFFFu, 0x34000000u, 0x46FFFE00u, 0xC7000000u,
        };

        // How the floats of a launch are drawn.
        enum Profile : uint32_t
        {
            kScene, // values of a 3D scene: exponents 2^-15..2^15, small integers, a few specials
            kWide,  // any normal exponent, more specials
            kRaw,   // any 32 bits
            kProfiles
        };
        const char *const kProfileNames[kProfiles] = {"scene", "wide", "raw"};

        uint32_t floatWord(Random &random, Profile profile)
        {
            const uint32_t pick = random.below(64u);
            if ((profile == kScene && pick < 2u) || (profile == kWide && pick < 8u) || (profile == kRaw && pick < 16u))
                return kSpecialWords[random.below(static_cast<uint32_t>(sizeof(kSpecialWords) / sizeof(kSpecialWords[0])))];
            const uint32_t sign = random.below(2u) << 31;
            const uint32_t mantissa = random.bits32() & 0x007FFFFFu;
            switch (profile)
            {
            case kScene:
                if (pick < 10u)
                {
                    // A small integer, or a half.
                    const float value = static_cast<float>(static_cast<int32_t>(random.below(65u)) - 32) * (random.below(2u) ? 1.0f : 0.5f);
                    uint32_t bits;
                    std::memcpy(&bits, &value, sizeof(bits));
                    return bits;
                }
                return sign | ((112u + random.below(31u)) << 23) | mantissa;
            case kWide:
                return sign | ((1u + random.below(254u)) << 23) | mantissa;
            default:
                return random.bits32();
            }
        }

        struct Vu0Launch
        {
            Profile profile = kScene;
            VU1State state{};
            std::vector<uint8_t> data = std::vector<uint8_t>(kVu0Data);
        };

        // A launch as PS2Runtime::executeVU0Microprogram hands it to the interpreter: m_vu0.reset(), then
        // copyVu0ContextToState() (the whole state zeroed, then VF, VI as 16-bit values, ACC, Q, P, I, R with its
        // fixed exponent, PC, MAC, clip, status, ITOP, the D/T enables, VF00 and VI00). Data memory: the dump's
        // (taken in the game) one launch in eight, synthetic words otherwise.
        void makeLaunch(uint64_t seed, uint32_t entryPc, uint64_t index, const uint8_t *dumpData, Vu0Launch &launch)
        {
            Random random(seed * 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(entryPc) << 40) ^ index);
            const uint32_t pick = random.below(100u);
            launch.profile = pick < 55u ? kScene : (pick < 85u ? kWide : kRaw);
            VU1State &s = launch.state;
            std::memset(&s, 0, sizeof(s));
            for (uint32_t reg = 1; reg < 32u; ++reg)
            {
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    const uint32_t bits = floatWord(random, launch.profile);
                    std::memcpy(&s.vf[reg][lane], &bits, sizeof(bits));
                }
            }
            for (uint32_t lane = 0; lane < 4u; ++lane)
            {
                const uint32_t bits = floatWord(random, launch.profile);
                std::memcpy(&s.acc[lane], &bits, sizeof(bits));
            }
            for (float *value : {&s.q, &s.p, &s.i})
            {
                const uint32_t bits = floatWord(random, launch.profile);
                std::memcpy(value, &bits, sizeof(bits));
            }
            s.r = 0x3F800000u | (random.bits32() & 0x007FFFFFu);
            for (uint32_t reg = 1; reg < 16u; ++reg)
            {
                const uint32_t bits = random.bits32();
                s.vi[reg] = random.below(4u) == 0u ? static_cast<int32_t>(bits & 0xFFu)
                                                   : static_cast<int32_t>(static_cast<int16_t>(bits & 0xFFFFu));
            }
            s.pc = random.bits32() & 0xFF8u;
            s.mac = random.bits32() & 0xFFFFu;
            s.clip = random.bits32() & 0xFFFFFFu;
            s.status = random.bits32() & 0xFFFu;
            s.itop = random.bits32() & 0x3FFu;
            s.dBitEnabled = random.below(2u) != 0u;
            s.tBitEnabled = random.below(2u) != 0u;
            s.vf[0][0] = 0.0f;
            s.vf[0][1] = 0.0f;
            s.vf[0][2] = 0.0f;
            s.vf[0][3] = 1.0f;
            s.vi[0] = 0;

            if (random.below(8u) == 0u)
                std::memcpy(launch.data.data(), dumpData, kVu0Data);
            else
            {
                for (uint32_t offset = 0; offset < kVu0Data; offset += 4u)
                {
                    const uint32_t bits = floatWord(random, launch.profile);
                    std::memcpy(launch.data.data() + offset, &bits, sizeof(bits));
                }
            }
        }

        // What the glue does before a translated VU0 launch: execute()'s prologue on the prepared state.
        void prepareVu0Launch(VU1State &state, uint32_t entryPc)
        {
            state.pc = entryPc & (kVu0Code - 1u);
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

        // Upstream's interpreter as executeVU0Microprogram runs it, on a PS2Memory and GS fixture (the micro memory
        // is the fixture's VU0 code, so the interpreter's decode cache works as in the game).
        class Vu0Oracle
        {
        public:
            bool initialize(const uint8_t *code, std::string &error)
            {
                m_memory = std::make_unique<PS2Memory>();
                m_gs = std::make_unique<GS>();
                if (!m_memory->initialize() || !m_memory->getVU0Code() || !m_memory->getVU0Data())
                {
                    error = "PS2Memory::initialize failed";
                    return false;
                }
                m_gs->init(m_memory->getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory->gs());
                std::memcpy(m_memory->getVU0Code(), code, kVu0Code);
                m_memory->markVU0CodeModified();
                m_vu = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU0);
                return true;
            }

            OracleEnd run(const VU1State &input, uint32_t entryPc, uint8_t *data, VU1State &output, uint64_t &cycles, uint64_t &ticks)
            {
                const uint64_t errorsBefore = ps2_log::runtime_log_next_seq();
                const uint64_t start = ticksNow();
                m_vu->reset();
                m_vu->state() = input;
                m_vu->execute(m_memory->getVU0Code(), kVu0Code, data, kVu0Data, *m_gs, m_memory.get(), entryPc, 0u, input.itop, kVu0Budget);
                ticks = ticksNow() - start;
                output = m_vu->state();
                cycles = output.cycles;
                if (ps2_log::runtime_log_next_seq() != errorsBefore)
                    return OracleEnd::Error;
                return cycles >= kVu0Budget ? OracleEnd::Budget : OracleEnd::Ended;
            }

            // The same launch one pair a call (execute() then resume() with a budget of one cycle): marks the pairs
            // it executes. Returns false when it did not end as run() does.
            bool runStepping(const VU1State &input, uint32_t entryPc, uint8_t *data, VU1State &output, std::vector<uint8_t> &executed)
            {
                const uint64_t errorsBefore = ps2_log::runtime_log_next_seq();
                m_vu->reset();
                m_vu->state() = input;
                VU1State &state = m_vu->state();
                uint32_t pc = entryPc & (kVu0Code - 1u);
                bool ebit = false;
                bool first = true;
                uint64_t lastCycles = 0;
                bool ended = false;
                for (;;)
                {
                    if (first)
                        m_vu->execute(m_memory->getVU0Code(), kVu0Code, data, kVu0Data, *m_gs, m_memory.get(), entryPc, 0u, input.itop, 1u);
                    else
                        m_vu->resume(m_memory->getVU0Code(), kVu0Code, data, kVu0Data, *m_gs, m_memory.get(), 0u, input.itop, 1u);
                    first = false;
                    if (state.pc != pc)
                        executed[pc / 8u] = 1u;
                    const bool stuck = state.cycles == lastCycles;
                    lastCycles = state.cycles;
                    if (stuck || ps2_log::runtime_log_next_seq() != errorsBefore)
                        break;
                    if (ebit && !state.ebit)
                    {
                        ended = true;
                        break;
                    }
                    if (state.cycles >= kVu0Budget)
                        break;
                    pc = state.pc;
                    ebit = state.ebit;
                }
                output = state;
                return ended;
            }

        private:
            std::unique_ptr<PS2Memory> m_memory;
            std::unique_ptr<GS> m_gs;
            std::unique_ptr<VU1Interpreter> m_vu;
        };

        struct EntryStats
        {
            uint64_t launches = 0;
            uint64_t ended = 0;
            uint64_t budget = 0;
            uint64_t error = 0;
            uint64_t translated = 0;
            uint64_t unknownTarget = 0;
            uint64_t compared = 0;
            uint64_t mismatches = 0;
            uint64_t cycles = 0;
            uint64_t maxCycles = 0;
            uint64_t byProfile[kProfiles] = {};
            // --coverage
            uint64_t stepped = 0;
            uint64_t steppedDifferent = 0;
            std::vector<uint8_t> executed = std::vector<uint8_t>(kVu0Code / 8u, uint8_t{0});
            // --bench
            uint64_t benchLaunches = 0;
            uint64_t oracleTicks = 0;
            uint64_t translationTicks = 0;
            // --fault
            uint64_t damaged = 0;
            uint64_t damagedReported = 0;
        };

        // The fields a translated VU0 launch must reproduce: everything copyVu0StateToContext copies back but MAC
        // and status, and also the branch and E state (as for VU1), the constants and the inputs (untouched).
        constexpr uint32_t kVu0Compared = kFieldCompared | kFieldConstant | kFieldInput;

        Difference compareVu0(const VU1State &expected, const uint8_t *expectedData, const VU1State &actual, const uint8_t *actualData)
        {
            Difference difference = compareState(expected, actual, kVu0Compared);
            if (difference)
                return difference;
            for (uint32_t offset = 0; offset < kVu0Data; offset += 4u)
            {
                if (std::memcmp(expectedData + offset, actualData + offset, 4u) == 0)
                    continue;
                char text[64];
                std::snprintf(text, sizeof(text), "data qword 0x%02X word %u", offset / 16u, (offset / 4u) & 3u);
                uint32_t a = 0, b = 0;
                std::memcpy(&a, expectedData + offset, 4u);
                std::memcpy(&b, actualData + offset, 4u);
                char va[16], vb[16];
                std::snprintf(va, sizeof(va), "%08X", a);
                std::snprintf(vb, sizeof(vb), "%08X", b);
                difference.any = true;
                difference.field = text;
                difference.group = "data";
                difference.expected = va;
                difference.actual = vb;
                break;
            }
            return difference;
        }

        // Damages one field of a translated result (--fault), rotating over the compared fields and data memory.
        // Returns the group the comparison must report.
        std::string damage(uint64_t kind, VU1State &state, uint8_t *data)
        {
            static const std::vector<const StateField *> fields = []
            {
                std::vector<const StateField *> list;
                for (const StateField &field : stateFields())
                {
                    if ((field.fieldClass & kVu0Compared) != 0u)
                        list.push_back(&field);
                }
                return list;
            }();
            const uint64_t slot = kind % (fields.size() + 1u);
            if (slot == fields.size())
            {
                data[(kind * 52u) % kVu0Data] ^= 0x01u;
                return "data";
            }
            reinterpret_cast<uint8_t *>(&state)[fields[slot]->offset] ^= 0x01u;
            return fields[slot]->group;
        }
    }

    int runVu0(const Vu0Options &options)
    {
        std::vector<uint8_t> dump;
        std::string error;
        if (!vu1gen::readFile(options.dumpPath, dump, error) || dump.size() != kVu0Code + kVu0Data)
        {
            std::fprintf(stderr, "vu1difftest: %s\n", error.empty() ? "the VU0 dump must be 8 KB (code, then data)" : error.c_str());
            return 1;
        }
        const uint8_t *code = dump.data();
        const uint8_t *dumpData = dump.data() + kVu0Code;
        const uint64_t hash = vu1gen::imageHash(code, kVu0Code);
        const Vu0nProgram *program = vu0nFindProgram(code);
        size_t programCount = 0;
        vu0nPrograms(programCount);
        std::printf("VU0: dump %s, code hash %016llX; %u translated VU0 images in this build, %s\n", options.dumpPath.c_str(),
                    static_cast<unsigned long long>(hash), static_cast<unsigned>(programCount),
                    program ? (std::string("the dump's code is '") + program->name + "'").c_str() : "none for the dump's code");

        // The entries: those the translation handles, or every pair the analysis calls an entry (oracle side only).
        std::vector<uint32_t> entries;
        std::map<uint32_t, std::set<uint32_t>> reachable; // by entry, from the analysis
        vu1gen::ImagesConfig config;
        if (!options.imagesPath.empty())
        {
            if (!vu1gen::loadImagesConfig(options.imagesPath, config, error) || config.unit != vu1gen::VuUnit::Vu0)
            {
                std::fprintf(stderr, "vu1difftest: %s\n", error.empty() ? "--vu0-images needs a VU0 configuration" : error.c_str());
                return 1;
            }
            const vu1gen::ImageConfig *imageConfig = config.findByHash(hash);
            if (imageConfig)
            {
                vu1gen::Image image;
                image.config = imageConfig;
                image.code.assign(code, code + kVu0Code);
                image.hash = hash;
                vu1gen::ProgramFlow flow;
                if (!vu1gen::analyzeProgram(image, flow, error))
                {
                    std::fprintf(stderr, "vu1difftest: %s\n", error.c_str());
                    return 1;
                }
                for (const vu1gen::LaunchFlow &launch : flow.launches)
                    reachable[launch.start.pc].insert(launch.pcs.begin(), launch.pcs.end());
                if (!program)
                {
                    for (const auto &[pc, entry] : flow.entries)
                        entries.push_back(pc);
                }
            }
        }
        if (program)
        {
            for (uint32_t pc = 0; pc < kVu0Code; pc += 8u)
            {
                if (program->handles(pc))
                    entries.push_back(pc);
            }
        }
        if (options.onlyEntry >= 0)
            entries.assign(1u, static_cast<uint32_t>(options.onlyEntry) & 0xFF8u);
        if (entries.empty())
        {
            std::fprintf(stderr, "vu1difftest: no VU0 entry to run (no translated program for the dump's code; --vu0-images "
                                 "gives the analysis' entries)\n");
            return 1;
        }

        Vu0Oracle oracle;
        if (!oracle.initialize(code, error))
        {
            std::fprintf(stderr, "vu1difftest: %s\n", error.c_str());
            return 1;
        }

        std::map<uint32_t, EntryStats> stats;
        std::map<std::string, uint64_t> mismatchGroups;
        uint64_t reported = 0;
        uint64_t falseReports = 0;
        uint64_t faultCounter = 0;
        Vu0Launch launch;
        VU1State oracleOut{};
        VU1State translated{};
        VU1State stepped{};
        std::vector<uint8_t> oracleData(kVu0Data), translatedData(kVu0Data), steppedData(kVu0Data);
        for (const uint32_t entryPc : entries)
        {
            EntryStats &entry = stats[entryPc];
            const bool handled = program && program->handles(entryPc);
            for (uint64_t index = 0; index < options.launches; ++index)
            {
                makeLaunch(options.seed, entryPc, index, dumpData, launch);
                ++entry.launches;
                ++entry.byProfile[launch.profile];
                oracleData = launch.data;
                uint64_t cycles = 0, ticks = 0;
                const OracleEnd end = oracle.run(launch.state, entryPc, oracleData.data(), oracleOut, cycles, ticks);
                if (end == OracleEnd::Budget)
                {
                    ++entry.budget;
                    continue;
                }
                if (end == OracleEnd::Error)
                {
                    ++entry.error;
                    continue;
                }
                ++entry.ended;
                entry.cycles += cycles;
                entry.maxCycles = std::max(entry.maxCycles, cycles);

                if (options.coverage && index < 4000u)
                {
                    steppedData = launch.data;
                    const bool ended = oracle.runStepping(launch.state, entryPc, steppedData.data(), stepped, entry.executed);
                    ++entry.stepped;
                    if (!ended || compareState(oracleOut, stepped, kFieldAllButCycles) || steppedData != oracleData)
                        ++entry.steppedDifferent;
                }

                if (!handled)
                    continue;
                translated = launch.state;
                translatedData = launch.data;
                prepareVu0Launch(translated, entryPc);
                const Vu1nStatus status = vu0nRun(*program, translated, translatedData.data(), entryPc);
                if (status == Vu1nStatus::UnknownTarget)
                {
                    ++entry.unknownTarget;
                    continue;
                }
                if (status != Vu1nStatus::Done)
                    continue;
                ++entry.translated;
                std::string damagedGroup;
                if (options.fault != 0u && ++faultCounter % options.fault == 0u)
                {
                    damagedGroup = damage(faultCounter / options.fault, translated, translatedData.data());
                    ++entry.damaged;
                }
                ++entry.compared;
                const Difference difference = compareVu0(oracleOut, oracleData.data(), translated, translatedData.data());
                if (!damagedGroup.empty())
                {
                    if (difference && difference.group == damagedGroup)
                        ++entry.damagedReported;
                    continue;
                }
                if (!difference)
                    continue;
                if (options.fault != 0u)
                    ++falseReports;
                ++entry.mismatches;
                ++mismatchGroups[difference.group];
                if (reported++ < options.maxReport)
                    std::printf("   MISMATCH entry 0x%04X launch %llu (seed %llu, %s): %s expected %s, translation %s\n", entryPc,
                                static_cast<unsigned long long>(index), static_cast<unsigned long long>(options.seed),
                                kProfileNames[launch.profile], difference.field.c_str(), difference.expected.c_str(),
                                difference.actual.c_str());
            }

            // --bench: the launch as the runtime pays for it (reset, the state copied in, execute) against the
            // translated one (the state copied in, prepared, vu0nRun); best of --repeat runs of each launch.
            if (options.bench && handled)
            {
                const uint64_t benchCount = std::min<uint64_t>(options.launches, 2000u);
                for (uint64_t index = 0; index < benchCount; ++index)
                {
                    makeLaunch(options.seed, entryPc, index, dumpData, launch);
                    uint64_t bestOracle = ~0ull, bestTranslation = ~0ull;
                    bool ended = true;
                    for (uint32_t run = 0; run < options.repeat; ++run)
                    {
                        oracleData = launch.data;
                        uint64_t cycles = 0, ticks = 0;
                        ended = oracle.run(launch.state, entryPc, oracleData.data(), oracleOut, cycles, ticks) == OracleEnd::Ended;
                        bestOracle = std::min(bestOracle, ticks);
                        translatedData = launch.data;
                        const uint64_t start = ticksNow();
                        translated = launch.state;
                        prepareVu0Launch(translated, entryPc);
                        vu0nRun(*program, translated, translatedData.data(), entryPc);
                        bestTranslation = std::min(bestTranslation, ticksNow() - start);
                    }
                    if (!ended)
                        continue;
                    ++entry.benchLaunches;
                    entry.oracleTicks += bestOracle;
                    entry.translationTicks += bestTranslation;
                }
            }
        }

        // The report.
        const double ns = nanosecondsPerTick();
        std::printf("   entry  launches   ended  budget  error  translated  compared  mismatches  cycles/launch  max  scene/wide/raw");
        if (options.coverage)
            std::printf("  pairs executed / reachable");
        if (options.bench)
            std::printf("  oracle us  translation us  speed-up");
        std::printf("\n");
        EntryStats total;
        std::vector<uint8_t> allExecuted(kVu0Code / 8u, uint8_t{0});
        std::set<uint32_t> allReachable;
        uint64_t unknown = 0, damaged = 0, damagedReported = 0;
        for (const auto &[pc, e] : stats)
        {
            std::printf("   0x%04X %9llu %7llu %7llu %6llu %11llu %9llu %11llu %14.1f %4llu  %llu/%llu/%llu",
                        pc, static_cast<unsigned long long>(e.launches), static_cast<unsigned long long>(e.ended),
                        static_cast<unsigned long long>(e.budget), static_cast<unsigned long long>(e.error),
                        static_cast<unsigned long long>(e.translated), static_cast<unsigned long long>(e.compared),
                        static_cast<unsigned long long>(e.mismatches), e.ended ? static_cast<double>(e.cycles) / e.ended : 0.0,
                        static_cast<unsigned long long>(e.maxCycles), static_cast<unsigned long long>(e.byProfile[kScene]),
                        static_cast<unsigned long long>(e.byProfile[kWide]), static_cast<unsigned long long>(e.byProfile[kRaw]));
            if (options.coverage)
            {
                uint32_t executed = 0;
                for (size_t index = 0; index < e.executed.size(); ++index)
                {
                    executed += e.executed[index];
                    allExecuted[index] |= e.executed[index];
                }
                const auto found = reachable.find(pc);
                if (found != reachable.end())
                {
                    std::printf("  %5u / %u", executed, static_cast<unsigned>(found->second.size()));
                    allReachable.insert(found->second.begin(), found->second.end());
                }
                else
                    std::printf("  %5u", executed);
                if (e.steppedDifferent != 0u)
                    std::printf(" (stepped != at once: %llu)", static_cast<unsigned long long>(e.steppedDifferent));
            }
            if (options.bench && e.benchLaunches != 0u)
            {
                const double oracleUs = static_cast<double>(e.oracleTicks) * ns / 1000.0 / static_cast<double>(e.benchLaunches);
                const double translationUs = static_cast<double>(e.translationTicks) * ns / 1000.0 / static_cast<double>(e.benchLaunches);
                std::printf("  %9.3f  %14.3f  %8.1f", oracleUs, translationUs, translationUs > 0.0 ? oracleUs / translationUs : 0.0);
            }
            std::printf("\n");
            total.launches += e.launches;
            total.ended += e.ended;
            total.budget += e.budget;
            total.error += e.error;
            total.translated += e.translated;
            total.compared += e.compared;
            total.mismatches += e.mismatches;
            total.cycles += e.cycles;
            total.maxCycles = std::max(total.maxCycles, e.maxCycles);
            total.stepped += e.stepped;
            total.steppedDifferent += e.steppedDifferent;
            total.benchLaunches += e.benchLaunches;
            total.oracleTicks += e.oracleTicks;
            total.translationTicks += e.translationTicks;
            unknown += e.unknownTarget;
            damaged += e.damaged;
            damagedReported += e.damagedReported;
        }
        std::printf("   all    %9llu %7llu %7llu %6llu %11llu %9llu %11llu %14.1f %4llu\n",
                    static_cast<unsigned long long>(total.launches), static_cast<unsigned long long>(total.ended),
                    static_cast<unsigned long long>(total.budget), static_cast<unsigned long long>(total.error),
                    static_cast<unsigned long long>(total.translated), static_cast<unsigned long long>(total.compared),
                    static_cast<unsigned long long>(total.mismatches), total.ended ? static_cast<double>(total.cycles) / total.ended : 0.0,
                    static_cast<unsigned long long>(total.maxCycles));
        if (options.coverage)
        {
            uint32_t executed = 0;
            for (uint8_t flag : allExecuted)
                executed += flag;
            std::printf("   coverage: %u distinct pairs executed", executed);
            if (!allReachable.empty())
            {
                std::printf(" of %u reachable from these entries; never executed:", static_cast<unsigned>(allReachable.size()));
                uint32_t listed = 0;
                for (uint32_t pc : allReachable)
                {
                    if (!allExecuted[pc / 8u] && listed++ < 24u)
                        std::printf(" %04X", pc);
                }
                if (listed > 24u)
                    std::printf(" ... (%u)", listed);
            }
            std::printf("\n   stepped launches %llu, different from the launch at once %llu\n",
                        static_cast<unsigned long long>(total.stepped), static_cast<unsigned long long>(total.steppedDifferent));
        }
        if (options.bench && total.benchLaunches != 0u)
        {
            const double oracleUs = static_cast<double>(total.oracleTicks) * ns / 1000.0 / static_cast<double>(total.benchLaunches);
            const double translationUs = static_cast<double>(total.translationTicks) * ns / 1000.0 / static_cast<double>(total.benchLaunches);
            std::printf("   bench: %llu launches (best of %u), oracle %.3f us, translation %.3f us a launch: %.1f times\n",
                        static_cast<unsigned long long>(total.benchLaunches), options.repeat, oracleUs, translationUs,
                        translationUs > 0.0 ? oracleUs / translationUs : 0.0);
        }
        if (!mismatchGroups.empty())
        {
            std::printf("   first differing field, by group:");
            for (const auto &[group, count] : mismatchGroups)
                std::printf(" %s %llu", group.c_str(), static_cast<unsigned long long>(count));
            std::printf("\n");
        }
        if (unknown != 0u)
            std::printf("   UnknownTarget: %llu\n", static_cast<unsigned long long>(unknown));

        bool passed = total.mismatches == 0u && unknown == 0u && total.steppedDifferent == 0u;
        if (options.fault != 0u)
        {
            const bool machinery = damaged != 0u && damagedReported == damaged && falseReports == 0u;
            std::printf("VU0 comparison machinery: %llu results damaged, %llu reported with the damaged field, %llu reports "
                        "without damage: %s\n",
                        static_cast<unsigned long long>(damaged), static_cast<unsigned long long>(damagedReported),
                        static_cast<unsigned long long>(falseReports), machinery ? "PASSED" : "FAILED");
            return machinery ? 0 : 1;
        }
        std::printf("VU0: %llu launches compared, %llu mismatches: %s\n", static_cast<unsigned long long>(total.compared),
                    static_cast<unsigned long long>(total.mismatches), passed ? "PASSED" : "FAILED");
        return passed ? 0 : 1;
    }
}
