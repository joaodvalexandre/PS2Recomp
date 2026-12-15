// MKSM: the glue (glue/ps2_vu_translated.h) with a fake program table and a fake micro memory: no game, no generated
// code. vu1n_glue_tests links ps2_runtime, so it exists only inside a PS2Recomp build.
#include "test.h"

#include "ps2_runtime.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"

#include "ps2_vu_translated.h"
#include "vu1n_api.h"

#include <array>
#include <cstdlib>
#include <cstring>

// The runtime's table of recompiled functions, which the game's generated code defines (as ps2xTest's stand-in).
extern const uint32_t g_ps2RecompiledFunctionTableBase = 0x00000000u;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = PS2_RAM_SIZE;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = (g_ps2RecompiledFunctionTableEnd - g_ps2RecompiledFunctionTableBase) >> 2;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[g_ps2RecompiledFunctionTableSlotCount] = {};

namespace
{
    // The fake program: an image of zeros (what a fresh micro memory holds), one entry at pc 0; its code counts its
    // launches and writes a marker into data memory, and stores no packet.
    std::array<uint8_t, kVu1nCodeBytes> g_image{};
    std::array<uint8_t, kVu1nCodeBytes / 8> g_flags{};
    int g_fakeLaunches = 0;
    size_t g_tableCount = 0;
    Vu1nProgram g_program{};

    Vu1nStatus fakeRun(VU1State &, uint8_t *data, Vu1nHost &, uint32_t)
    {
        ++g_fakeLaunches;
        data[0] = 0xA5u;
        return Vu1nStatus::Done;
    }

    void setUpTable()
    {
        g_flags[0] = kVu1nEntry;
        g_program = Vu1nProgram{"fake", g_image.data(), g_flags.data(), 0u, fakeRun};
    }
}

const Vu1nProgram *vu1nPrograms(size_t &count)
{
    count = g_tableCount;
    return g_tableCount ? &g_program : nullptr;
}

const Vu0nProgram *vu0nPrograms(size_t &count)
{
    count = 0u;
    return nullptr;
}

TEST_CASE(glue_without_programs_leaves_the_callbacks_alone)
{
    g_tableCount = 0u;
    PS2Runtime runtime;
    CHECK(runtime.memory().initialize());
    int interpreted = 0;
    runtime.memory().setVu1MscalCallback([&](uint32_t, uint32_t, uint32_t) { ++interpreted; });
    CHECK(!ps2xInstallVuTranslation(runtime));
    runtime.memory().m_vu1MscalCallback(0u, 0u, 0u);
    CHECK_EQ(interpreted, 1);
    CHECK_EQ(g_fakeLaunches, 0);
}

TEST_CASE(glue_runs_a_launch_of_a_known_image_translated)
{
    setUpTable();
    g_tableCount = 1u;
    g_fakeLaunches = 0;
    PS2Runtime runtime;
    CHECK(runtime.memory().initialize());
    int interpreted = 0;
    runtime.memory().setVu1MscalCallback([&](uint32_t, uint32_t, uint32_t) { ++interpreted; });
    runtime.memory().setVu1MscntCallback([&](uint32_t, uint32_t) { ++interpreted; });
    std::memset(runtime.memory().getVU1Code(), 0, PS2_VU1_CODE_SIZE);
    CHECK(ps2xInstallVuTranslation(runtime));

    runtime.memory().getVU1Data()[0] = 0u;
    runtime.memory().m_vu1MscalCallback(0u, 0u, 0u); // the entry the program handles
    CHECK_EQ(g_fakeLaunches, 1);
    CHECK_EQ(interpreted, 0);
    CHECK_EQ(static_cast<unsigned>(runtime.memory().getVU1Data()[0]), 0xA5u);

    runtime.memory().m_vu1MscalCallback(8u, 0u, 0u); // not an entry: the interpreter's callback
    CHECK_EQ(g_fakeLaunches, 1);
    CHECK_EQ(interpreted, 1);

    g_tableCount = 0u;
}

TEST_CASE(glue_leaves_a_micro_memory_that_is_no_image_to_the_interpreter)
{
    setUpTable();
    g_tableCount = 1u;
    g_fakeLaunches = 0;
    PS2Runtime runtime;
    CHECK(runtime.memory().initialize());
    int interpreted = 0;
    runtime.memory().setVu1MscalCallback([&](uint32_t, uint32_t, uint32_t) { ++interpreted; });
    runtime.memory().setVu1MscntCallback([&](uint32_t, uint32_t) { ++interpreted; });
    std::memset(runtime.memory().getVU1Code(), 0, PS2_VU1_CODE_SIZE);
    runtime.memory().getVU1Code()[0] = 1u; // not the image of the program
    CHECK(ps2xInstallVuTranslation(runtime));
    runtime.memory().m_vu1MscalCallback(0u, 0u, 0u);
    CHECK_EQ(g_fakeLaunches, 0);
    CHECK_EQ(interpreted, 1);
}

TEST_CASE(glue_environment_zero_keeps_the_interpreter)
{
    setUpTable();
    g_tableCount = 1u;
    g_fakeLaunches = 0;
#ifdef _WIN32
    _putenv_s("PS2X_VU1", "0");
#else
    setenv("PS2X_VU1", "0", 1);
#endif
    PS2Runtime runtime;
    CHECK(runtime.memory().initialize());
    int interpreted = 0;
    runtime.memory().setVu1MscalCallback([&](uint32_t, uint32_t, uint32_t) { ++interpreted; });
    ps2xInstallVuTranslation(runtime);
    runtime.memory().m_vu1MscalCallback(0u, 0u, 0u);
    CHECK_EQ(interpreted, 1);
    CHECK_EQ(g_fakeLaunches, 0);
#ifdef _WIN32
    _putenv_s("PS2X_VU1", "");
#else
    unsetenv("PS2X_VU1");
#endif
    g_tableCount = 0u;
}
