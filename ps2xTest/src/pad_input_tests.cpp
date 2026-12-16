#include "MiniTest.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "Stubs/Pad.h"
#include "runtime/ps2_pad_bindings.h"
#include "runtime/ps2_pad.h"
#include "runtime/ps2_pad_script.h" // MKSM
#include <algorithm>
#include <cstdlib>

#include <vector>
#include <cstdint>
#include <cstring>
#include <string>


namespace
{
    constexpr uint32_t kPadDataAddr = 0x1000;

    constexpr uint16_t kPadBtnSelect = 1u << 0;
    constexpr uint16_t kPadBtnL3 = 1u << 1;
    constexpr uint16_t kPadBtnR3 = 1u << 2;
    constexpr uint16_t kPadBtnStart = 1u << 3;
    constexpr uint16_t kPadBtnUp = 1u << 4;
    constexpr uint16_t kPadBtnRight = 1u << 5;
    constexpr uint16_t kPadBtnDown = 1u << 6;
    constexpr uint16_t kPadBtnLeft = 1u << 7;
    constexpr uint16_t kPadBtnL2 = 1u << 8;
    constexpr uint16_t kPadBtnR2 = 1u << 9;
    constexpr uint16_t kPadBtnL1 = 1u << 10;
    constexpr uint16_t kPadBtnR1 = 1u << 11;
    constexpr uint16_t kPadBtnTriangle = 1u << 12;
    constexpr uint16_t kPadBtnCircle = 1u << 13;
    constexpr uint16_t kPadBtnCross = 1u << 14;
    constexpr uint16_t kPadBtnSquare = 1u << 15;

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    void openPadPort(R5900Context &ctx, std::vector<uint8_t> &rdram, uint32_t port = 0, uint32_t slot = 0)
    {
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 5, slot);
        setRegU32(ctx, 6, kPadDataAddr + 0x200u);
        ps2_stubs::scePadPortOpen(rdram.data(), &ctx, nullptr);
    }

    void closePadPort(R5900Context &ctx, std::vector<uint8_t> &rdram, uint32_t port = 0, uint32_t slot = 0)
    {
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 5, slot);
        ps2_stubs::scePadPortClose(rdram.data(), &ctx, nullptr);
    }

    void runPadRead(R5900Context &ctx, std::vector<uint8_t> &rdram, uint32_t port = 0)
    {
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 5, 0u);
        setRegU32(ctx, 6, kPadDataAddr); // a2
        ps2_stubs::scePadRead(rdram.data(), &ctx, nullptr);
    }

    uint16_t readButtons(const std::vector<uint8_t> &rdram)
    {
        const uint8_t *data = rdram.data() + kPadDataAddr;
        return static_cast<uint16_t>(data[2] | (data[3] << 8));
    }
}

void register_pad_input_tests()
{
    MiniTest::Case("PadInput", [](TestCase &tc)
                   {
        tc.Run("the pad script parser reads times, buttons, holds, ports and sticks", [](TestCase &t)
        {
            std::vector<std::string> problems;
            const auto script = ps2ParsePadScript("50:start:0.5,6:cross,9:cross+r1,12:lup,14:triangle@2:0.2", &problems);
            t.IsTrue(problems.empty(), "no problems");
            t.Equals(script.size(), static_cast<size_t>(5), "five presses");
            t.IsTrue(script[0].at == 6.0 && script[0].mask == (1u << 14) && script[0].port == -1, "sorted by time: cross");
            t.IsTrue(script[0].hold == 0.08, "the default hold");
            t.IsTrue(script[1].mask == ((1u << 14) | (1u << 11)), "buttons join with +");
            t.IsTrue(script[2].mask == 0u && script[2].ly == 0x00 && script[2].lx == 0x80, "a stick direction");
            t.IsTrue(script[3].port == 1 && script[3].mask == (1u << 12) && script[3].hold == 0.2, "@2 and a hold");
            t.IsTrue(script[4].at == 50.0 && script[4].mask == (1u << 3) && script[4].hold == 0.5, "start held 0.5 s");
        });

        tc.Run("the pad script parser reports what it cannot read", [](TestCase &t)
        {
            std::vector<std::string> problems;
            const auto script = ps2ParsePadScript("1:cross,2,3:bogus,,4:a:b:c,5:down", &problems);
            t.Equals(script.size(), static_cast<size_t>(2), "cross and down remain");
            t.Equals(problems.size(), static_cast<size_t>(3), "a missing field, an unknown button, too many fields");
            t.IsTrue(ps2ParsePadScript("", nullptr).empty(), "an empty script");
            t.IsTrue(ps2PadHostDisabled("0") && !ps2PadHostDisabled("1") && !ps2PadHostDisabled("") &&
                         !ps2PadHostDisabled(nullptr) && !ps2PadHostDisabled("00"),
                     "only 0 turns the host pad off");
        });

        tc.Run("scePadRead uses override state", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~kPadBtnCross & ~kPadBtnStart);
            ps2_stubs::setPadOverrideState(buttons, 0x00, 0xFF, 0x10, 0xEE);

            runPadRead(ctx, rdram);

            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadRead should return 1");
            t.Equals(readButtons(rdram), buttons, "button bitmask should match override state");
            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[4], static_cast<uint8_t>(0x10), "rx should match override");
            t.Equals(data[5], static_cast<uint8_t>(0xEE), "ry should match override");
            t.Equals(data[6], static_cast<uint8_t>(0x00), "lx should match override");
            t.Equals(data[7], static_cast<uint8_t>(0xFF), "ly should match override");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        // MKSM: the IOP's pad driver keeps the buffer given to scePadPortOpen up to date (two 128-byte halves, each
        // starting with the 32 bytes scePadRead returns). a game may read its buttons from there;
        // with the buffer left at zero every button looked held and no press registered.
        // MKSM: a port's own override comes before the one of every port, and leaves the other port alone
        tc.Run("scePadRead uses a port's own override first", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram, 0);
            openPadPort(ctx, rdram, 1);

            const uint16_t all = static_cast<uint16_t>(0xFFFFu & ~kPadBtnCross);
            const uint16_t second = static_cast<uint16_t>(0xFFFFu & ~kPadBtnStart);
            ps2_stubs::setPadOverrideState(all, 0x80, 0x80, 0x80, 0x80);
            ps2_stubs::setPadPortOverrideState(1, second, 0x80, 0x80, 0x80, 0x80);

            runPadRead(ctx, rdram, 0);
            t.Equals(readButtons(rdram), all, "port 0 should read the override of every port");
            runPadRead(ctx, rdram, 1);
            t.Equals(readButtons(rdram), second, "port 1 should read its own override");

            ps2_stubs::clearPadPortOverrideState(1);
            runPadRead(ctx, rdram, 1);
            t.Equals(readButtons(rdram), all, "port 1 should read the override of every port once its own is cleared");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram, 1);
            closePadPort(ctx, rdram, 0);
        });

        tc.Run("scePadRead keeps the port's DMA buffer up to date", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            const uint8_t *dma = rdram.data() + kPadDataAddr + 0x200u;
            for (const uint32_t half : {0x00u, 0x80u})
            {
                t.Equals(static_cast<uint32_t>(dma[half + 2u] | (dma[half + 3u] << 8)), 0xFFFFu,
                         "a freshly opened port's DMA buffer should show every button released");
                t.Equals(static_cast<uint32_t>(dma[half + 6u]), 0x80u, "and the sticks centred");
            }

            const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~kPadBtnCross);
            ps2_stubs::setPadOverrideState(buttons, 0x80, 0x80, 0x80, 0x80);
            runPadRead(ctx, rdram);

            for (const uint32_t half : {0x00u, 0x80u})
            {
                t.IsTrue(std::memcmp(dma + half, rdram.data() + kPadDataAddr, 32u) == 0,
                         "each half of the DMA buffer should hold the data scePadRead returned");
            }
            t.Equals(static_cast<uint16_t>(dma[2] | (dma[3] << 8)), buttons,
                     "the buttons in the DMA buffer should be the pad's (cross held)");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("scePadRead button bits are active-low", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            struct ButtonCase
            {
                uint16_t mask;
                const char *name;
            };

            const ButtonCase cases[] = {
                {kPadBtnSelect, "select"},
                {kPadBtnL3, "l3"},
                {kPadBtnR3, "r3"},
                {kPadBtnStart, "start"},
                {kPadBtnUp, "up"},
                {kPadBtnRight, "right"},
                {kPadBtnDown, "down"},
                {kPadBtnLeft, "left"},
                {kPadBtnL2, "l2"},
                {kPadBtnR2, "r2"},
                {kPadBtnL1, "l1"},
                {kPadBtnR1, "r1"},
                {kPadBtnTriangle, "triangle"},
                {kPadBtnCircle, "circle"},
                {kPadBtnCross, "cross"},
                {kPadBtnSquare, "square"}};

            for (const auto &entry : cases)
            {
                const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~entry.mask);
                ps2_stubs::setPadOverrideState(buttons, 0x80, 0x80, 0x80, 0x80);
                runPadRead(ctx, rdram);

                t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadRead should succeed for opened ports");
                const uint16_t mask = readButtons(rdram);
                t.IsTrue((mask & entry.mask) == 0, std::string("button should be active-low: ").append(entry.name));
            }

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("scePadGetButtonMask returns all buttons", [](TestCase &t)
               {
            R5900Context ctx;
            ps2_stubs::scePadGetButtonMask(nullptr, &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0xFFFF), "button mask should be 0xFFFF");
        });

        tc.Run("basic pad init/port/state functions return expected values", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInit should succeed");

            ps2_stubs::scePadInit2(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInit2 should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "closed port should report DISCONNECTED");

            openPadPort(ctx, rdram);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadPortOpen should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "scePadGetState should return STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetReqState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadGetReqState should return completed");

            ps2_stubs::scePadGetPortMax(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(2), "scePadGetPortMax should be 2");

            setRegU32(ctx, 4, 0u);
            ps2_stubs::scePadGetSlotMax(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadGetSlotMax should be 1");

            ps2_stubs::scePadGetModVersion(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0x0200), "scePadGetModVersion should be 0x0200");

            closePadPort(ctx, rdram);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadPortClose should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "closed port should return DISCONNECTED after close");
        });

        tc.Run("pad command state reports EXECCMD once before returning STABLE", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(5), "first state after mode command should be EXECCMD");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "second state after mode command should return STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(5), "first state after press-mode command should be EXECCMD");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "second state after press-mode command should return STABLE");

            closePadPort(ctx, rdram);
        });

        tc.Run("pad info and mode helpers return consistent values", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 6, static_cast<uint32_t>(-1));
            ps2_stubs::scePadInfoAct(rdram.data(), &ctx, nullptr);
            t.IsTrue(static_cast<uint32_t>(getRegU32(&ctx, 2)) >= 1u, "scePadInfoAct should report at least one actuator descriptor");

            ps2_stubs::scePadInfoComb(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadInfoComb should return 0");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "scePadInfoMode CURID should return digital at open");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, static_cast<uint32_t>(-1));
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.IsTrue(static_cast<uint32_t>(getRegU32(&ctx, 2)) >= 1u, "scePadInfoMode table count should be non-zero");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadInfoPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInfoPressMode should report pressure support");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should accept digital mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "CURID should switch to digital mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should accept analog mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "mode table entry should return DualShock in analog mode");

            closePadPort(ctx, rdram);
        });

        tc.Run("pads open in digital mode and switch to analog on scePadSetMainMode", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "freshly opened port should report STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "scePadInfoMode CURID should return digital at open");

            runPadRead(ctx, rdram);
            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[1], static_cast<uint8_t>(0x41), "mode byte should be 0x41 (digital) at open");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 3);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed switching to analog");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "scePadInfoMode CURID should return analog after SetMainMode");

            // scePadSetMainMode queues a one-shot EXECCMD transient state; pump scePadGetState
            // once so the port settles back to STABLE before reading, mirroring the existing
            // "pad command state reports EXECCMD once before returning STABLE" test.
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);

            runPadRead(ctx, rdram);
            t.Equals(data[1], static_cast<uint8_t>(0x73), "mode byte should be 0x73 (analog) after SetMainMode");

            closePadPort(ctx, rdram);
        });

        tc.Run("pad setters return success", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetActAlign(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActAlign should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetActDirect(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActDirect should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0xFFFFu);
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetReqState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetReqState should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetVrefParam(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetVrefParam should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetWarningLevel(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadSetWarningLevel should return 0");

            ps2_stubs::scePadEnd(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnd should succeed");

            openPadPort(ctx, rdram);
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadExitPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadExitPressMode should succeed");

            closePadPort(ctx, rdram);
        });

        tc.Run("scePadRead fills pressure bytes and honors button info mask", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0xFFFFu);
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should accept all buttons");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should enable pressure data");

            const uint16_t pressedButtons = static_cast<uint16_t>(0xFFFFu &
                                                                   ~kPadBtnLeft &
                                                                   ~kPadBtnUp &
                                                                   ~kPadBtnTriangle &
                                                                   ~kPadBtnCross &
                                                                   ~kPadBtnL1 &
                                                                   ~kPadBtnR2);
            ps2_stubs::setPadOverrideState(pressedButtons, 0x80, 0x80, 0x80, 0x80);
            runPadRead(ctx, rdram);

            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[8], static_cast<uint8_t>(0x00), "right pressure should be clear when not pressed");
            t.Equals(data[9], static_cast<uint8_t>(0xFF), "left pressure should be populated when pressed");
            t.Equals(data[10], static_cast<uint8_t>(0xFF), "up pressure should be populated when pressed");
            t.Equals(data[11], static_cast<uint8_t>(0x00), "down pressure should be clear when not pressed");
            t.Equals(data[12], static_cast<uint8_t>(0xFF), "triangle pressure should be populated when pressed");
            t.Equals(data[13], static_cast<uint8_t>(0x00), "circle pressure should be clear when not pressed");
            t.Equals(data[14], static_cast<uint8_t>(0xFF), "cross pressure should be populated when pressed");
            t.Equals(data[15], static_cast<uint8_t>(0x00), "square pressure should be clear when not pressed");
            t.Equals(data[16], static_cast<uint8_t>(0xFF), "L1 pressure should be populated when pressed");
            t.Equals(data[17], static_cast<uint8_t>(0x00), "L2 pressure should be clear when not pressed");
            t.Equals(data[18], static_cast<uint8_t>(0x00), "R1 pressure should be clear when not pressed");
            t.Equals(data[19], static_cast<uint8_t>(0xFF), "R2 pressure should be populated when pressed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, static_cast<uint32_t>(kPadBtnL1 | kPadBtnR2));
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should narrow the enabled pressure mask");

            runPadRead(ctx, rdram);

            t.Equals(data[9], static_cast<uint8_t>(0x00), "masked-out direction pressure should clear");
            t.Equals(data[10], static_cast<uint8_t>(0x00), "masked-out direction pressure should clear");
            t.Equals(data[12], static_cast<uint8_t>(0x00), "masked-out face-button pressure should clear");
            t.Equals(data[14], static_cast<uint8_t>(0x00), "masked-out face-button pressure should clear");
            t.Equals(data[16], static_cast<uint8_t>(0xFF), "enabled L1 pressure should remain populated");
            t.Equals(data[19], static_cast<uint8_t>(0xFF), "enabled R2 pressure should remain populated");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("pad string helpers map state codes", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            setRegU32(ctx, 4, 1);
            setRegU32(ctx, 5, kPadDataAddr);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr)).find("FINDPAD") != std::string::npos,
                     "state 1 should map to FINDPAD");

            setRegU32(ctx, 4, 0);
            setRegU32(ctx, 5, kPadDataAddr + 64);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 64)).find("DISCONNECTED") != std::string::npos,
                     "state 0 should map to DISCONNECTED");

            setRegU32(ctx, 4, 1);
            setRegU32(ctx, 5, kPadDataAddr + 128);
            ps2_stubs::scePadReqIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 128)).find("BUSY") != std::string::npos,
                     "req state 1 should map to BUSY");
        });
        tc.Run("scePadGetFrameCount increments", [](TestCase &t)
               {
            R5900Context ctx;
            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            const uint32_t first = getRegU32(&ctx, 2);
            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            const uint32_t second = getRegU32(&ctx, 2);
            t.Equals(second, first + 1, "frame count should increment");
        });

        tc.Run("scePadStateIntToStr and scePadReqIntToStr write strings", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            setRegU32(ctx, 4, 6);
            setRegU32(ctx, 5, kPadDataAddr);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            const char *stateStr = reinterpret_cast<const char *>(rdram.data() + kPadDataAddr);
            t.IsTrue(std::string(stateStr).find("STABLE") != std::string::npos, "state string should include STABLE");

            setRegU32(ctx, 4, 0);
            setRegU32(ctx, 5, kPadDataAddr + 64);
            ps2_stubs::scePadReqIntToStr(rdram.data(), &ctx, nullptr);
            const char *reqStr = reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 64);
            t.IsTrue(std::string(reqStr).find("COMPLETE") != std::string::npos, "req string should include COMPLETE");
        });

        // MKSM: patch 0096: the keys and gamepad buttons bound to each PS2 button
        tc.Run("pad bindings parse, format and come from PS2X_PAD_<BUTTON> with the defaults kept otherwise", [](TestCase &t)
        {
            using namespace PS2PadBindings;
            const Map d = defaults();
            t.IsTrue(format(d.buttons[Cross]) == "X SPACE PAD_SOUTH", "cross: X, Space and the south face button");
            t.IsTrue(format(d.buttons[L3]) == "PAD_L3", "L3: the left stick's button only");
            Binding b;
            t.IsTrue(parse("left_control, kp_5 pad_east", b) && b.keys.size() == 2 && b.pads.size() == 1 &&
                         format(b) == "LEFT_CONTROL KP_5 PAD_EAST", "names in any case, commas or spaces");
            t.IsTrue(parse("none", b) && b.keys.empty() && b.pads.empty() && format(b) == "none", "none binds nothing");
            t.IsTrue(parse("X X PAD_SOUTH PAD_SOUTH", b) && b.keys.size() == 1 && b.pads.size() == 1, "each name once");
            std::string bad;
            t.IsTrue(!parse("X BANANA", b, &bad) && bad == "BANANA", "an unknown name refused");
            for (int i = 0; i < Count; ++i)
            {
                Binding again;
                t.IsTrue(parse(format(d.buttons[i]), again) && again == d.buttons[i], std::string("round trip: ") + kButtons[i].name);
            }
            const auto setVariable = [](const char *name, const char *value) {
#ifdef _WIN32
                _putenv_s(name, value ? value : "");
#else
                if (value)
                    setenv(name, value, 1);
                else
                    unsetenv(name);
#endif
            };
            setVariable("PS2X_PAD_CROSS", "K PAD_EAST");
            setVariable("PS2X_PAD_CIRCLE", "NOT_A_KEY");
            std::string problems;
            const Map m = fromEnvironment(&problems);
            setVariable("PS2X_PAD_CROSS", nullptr);
            setVariable("PS2X_PAD_CIRCLE", nullptr);
            t.IsTrue(format(m.buttons[Cross]) == "K PAD_EAST", "cross from its variable");
            t.IsTrue(m.buttons[Circle] == d.buttons[Circle] && problems.find("PS2X_PAD_CIRCLE") != std::string::npos,
                     "a variable that does not parse: the default kept, the problem named");
            t.IsTrue(m.buttons[Square] == d.buttons[Square], "the others: their defaults");

            // MKSM: patch 0097: the menus' own bindings
            t.IsTrue(menuEnvironment(Cross) == "PS2X_PAD_MENU_CROSS", "a menu button's variable");
            t.IsTrue(menuButton(Up) && menuButton(Triangle) && !menuButton(L1) && !menuButton(Start),
                     "the menus rebind the d-pad and the face buttons");
            setVariable("PS2X_PAD_MENU_TRIANGLE", "BACKSPACE PAD_EAST");
            setVariable("PS2X_PAD_MENU_SQUARE", "NOT_A_KEY");
            problems.clear();
            const Map menu = menuFromEnvironment(m, &problems);
            setVariable("PS2X_PAD_MENU_TRIANGLE", nullptr);
            setVariable("PS2X_PAD_MENU_SQUARE", nullptr);
            t.IsTrue(format(menu.buttons[Triangle]) == "BACKSPACE PAD_EAST", "a menu button from its variable");
            t.IsTrue(menu.buttons[Cross] == d.buttons[Cross], "a menu button without a variable: its default, not the gameplay's");
            t.IsTrue(menu.buttons[Square] == d.buttons[Square] && problems.find("PS2X_PAD_MENU_SQUARE") != std::string::npos,
                     "a menu variable that does not parse: the default kept, the problem named");
            t.IsTrue(menu.buttons[L1] == m.buttons[L1] && menu.buttons[Start] == m.buttons[Start],
                     "the other buttons: the gameplay's bindings");

            // MKSM: patch 0099: Esc is no binding's
            t.IsTrue(parse("ESCAPE C", b) && b.keys.size() == 1 && format(b) == "C", "Esc left out of a binding");
            t.IsTrue(buttonNamed("select") == Select && buttonNamed("TRIANGLE") == Triangle && buttonNamed("x") < 0 &&
                         buttonNamed(nullptr) < 0,
                     "Esc's buttons by name");
            for (int i = 0; i < Count; ++i)
                t.IsTrue(std::string(kButtons[i].defaults).find("ESCAPE") == std::string::npos, "no default has Esc");

            // MKSM: patch 0100: no device is "used last" before a key, button or stick moved
            t.IsTrue(PSPadBackend::lastInputDevice() == PSPadBackend::InputDevice::None && PSPadBackend::lastGamepadName().empty(),
                     "no device used yet");

            // MKSM: patch 0098: keys on the sticks, and the d-pad's own defaults in menus
            t.IsTrue(format(d.sticks[LeftStickUp]) == "W" && format(d.sticks[RightStickRight]) == "L",
                     "the left stick on WASD, the right on IJKL");
            t.IsTrue(format(d.buttons[Up]) == "UP PAD_UP" && format(menu.buttons[Up]) == "UP W PAD_UP",
                     "W moves in play, and is up in menus");
            t.IsTrue(kSticks[LeftStickUp].byte == 7 && kSticks[LeftStickUp].value == 0x00 &&
                         kSticks[RightStickRight].byte == 4 && kSticks[RightStickRight].value == 0xFF,
                     "a stick direction's byte and end");
            setVariable("PS2X_PAD_LSTICK_UP", "UP PAD_NORTH");
            const Map sticks = fromEnvironment();
            setVariable("PS2X_PAD_LSTICK_UP", nullptr);
            t.IsTrue(format(sticks.sticks[LeftStickUp]) == "UP PAD_NORTH" && sticks.sticks[LeftStickDown] == d.sticks[LeftStickDown],
                     "a stick direction from its variable, the others their defaults");
        });

        // MKSM: patch 0110: the read of the keys and the gamepad (PS2PadBindings::compose), without raylib
        tc.Run("pad read: keys, menu bindings, stick keys, Esc context and the device used last", [](TestCase &t)
        {
            using namespace PS2PadBindings;
            struct Fake
            {
                std::vector<int> keys, pads;
                float axes[4] = {0, 0, 0, 0};
                bool keyDown(int k) const { return std::find(keys.begin(), keys.end(), k) != keys.end(); }
                bool padDown(int b) const { return std::find(pads.begin(), pads.end(), b) != pads.end(); }
                float axis(int i) const { return axes[i]; }
            };
            const int escape[2] = {Select, Triangle};
            const Map play = defaults();
            std::string problems;
            const Map menu = menuFromEnvironment(play, &problems);
            const auto centre = [](uint8_t *d) { std::memset(d, 0, 32); d[4] = d[5] = d[6] = d[7] = 0x80; };
            const auto bit = [](uint16_t word, int button) { return (word & kButtons[button].mask) == 0; };
            uint8_t d[32];
            Used u;
            int ctx = -1;

            // a key and the gamepad press together; a key bound to two actions presses both
            Map two = play;
            parse("K", two.buttons[Cross]);
            parse("K", two.buttons[Circle]);
            Fake f;
            f.keys = {75};
            centre(d);
            u = Used{};
            uint16_t w = compose(two, false, true, true, escape, ctx, f, d, u);
            t.IsTrue(bit(w, Cross) && bit(w, Circle) && !bit(w, Square) && u.key && !u.pad, "a key bound twice presses both");

            // W: the left stick up in play, the d-pad up in a menu (and no stick push there)
            f = Fake{};
            f.keys = {87};
            centre(d);
            u = Used{};
            w = compose(play, false, true, false, escape, ctx, f, d, u);
            t.IsTrue(d[7] == 0x00 && d[6] == 0x80 && !bit(w, Up), "W in play: the stick, not the d-pad");
            centre(d);
            u = Used{};
            w = compose(menu, true, true, false, escape, ctx, f, d, u);
            t.IsTrue(d[7] == 0x80 && bit(w, Up), "W in a menu: the d-pad up, the stick at rest (a W held while the menu opens is up at once)");

            // opposite stick keys leave the stick where it was (the gamepad's value when there is one)
            f = Fake{};
            f.keys = {87, 83};
            f.axes[1] = 0.25f;
            centre(d);
            u = Used{};
            compose(play, false, true, true, escape, ctx, f, d, u);
            t.IsTrue(d[7] == static_cast<uint8_t>(128 + 0.25f * 127), "W and S together: the gamepad's own value");
            f.keys = {73, 76};
            centre(d);
            u = Used{};
            compose(play, false, true, false, escape, ctx, f, d, u);
            t.IsTrue(d[5] == 0x00 && d[4] == 0xFF, "I and L: up and right are different axes, both push");

            // a stick at rest, drifting: half the range is the limit for "the gamepad was used"
            f = Fake{};
            f.axes[0] = 0.5f;
            centre(d);
            u = Used{};
            compose(play, false, true, true, escape, ctx, f, d, u);
            t.IsTrue(!u.pad, "exactly half: not used");
            f.axes[0] = 0.51f;
            u = Used{};
            compose(play, false, true, true, escape, ctx, f, d, u);
            t.IsTrue(u.pad && d[6] == static_cast<uint8_t>(128 + 0.51f * 127), "past half: used");
            f.axes[0] = -1.0f;
            compose(play, false, true, true, escape, ctx, f, d, u);
            t.IsTrue(d[6] == 1, "a full left stick is 1, never 0");

            // no gamepad: its buttons and axes are ignored; port 1 has no keyboard
            f = Fake{};
            f.pads = {7};
            f.axes[0] = 1.0f;
            f.keys = {88};
            centre(d);
            u = Used{};
            w = compose(play, false, false, false, escape, ctx, f, d, u);
            t.IsTrue(w == 0xFFFF && d[6] == 0x80 && !u.key && !u.pad, "no keyboard, no gamepad: nothing");
            centre(d);
            u = Used{};
            w = compose(play, false, false, true, escape, ctx, f, d, u);
            t.IsTrue(bit(w, Cross) && !u.key && u.pad && d[6] == 255, "player 2: the gamepad only");

            // a gamepad button on a stick binding counts as the gamepad used
            Map padStick = play;
            parse("PAD_NORTH", padStick.sticks[LeftStickUp]);
            f = Fake{};
            f.pads = {5};
            centre(d);
            u = Used{};
            compose(padStick, false, true, true, escape, ctx, f, d, u);
            t.IsTrue(d[7] == 0x00 && u.pad, "a gamepad button that pushes a stick: the gamepad used");

            // Esc: the button of the place it was pressed in, until released
            f = Fake{};
            f.keys = {256};
            ctx = -1;
            centre(d);
            u = Used{};
            w = compose(play, false, true, false, escape, ctx, f, d, u);
            t.IsTrue(bit(w, Select) && !bit(w, Triangle) && ctx == 0 && u.key, "Esc in play: Select");
            w = compose(menu, true, true, false, escape, ctx, f, d, u);
            t.IsTrue(bit(w, Select) && !bit(w, Triangle) && ctx == 0, "held while a menu opens: still Select, not Back");
            f.keys.clear();
            compose(menu, true, true, false, escape, ctx, f, d, u);
            t.IsTrue(ctx == -1, "released: the context is forgotten");
            f.keys = {256};
            w = compose(menu, true, true, false, escape, ctx, f, d, u);
            t.IsTrue(bit(w, Triangle) && !bit(w, Select) && ctx == 1, "Esc in a menu: Triangle");
            const int none[2] = {-1, -1};
            f.keys = {256};
            ctx = -1;
            w = compose(play, false, true, false, none, ctx, f, d, u);
            t.IsTrue(w == 0xFFFF, "Esc with no button set: nothing");
            f.keys = {256};
            w = compose(play, false, false, false, escape, ctx, f, d, u);
            t.IsTrue(w == 0xFFFF, "Esc on player 2's port: nothing");

            // the device the prompts follow
            Used key, pad, none_;
            key.key = true;
            pad.pad = true;
            Used both;
            both.key = both.pad = true;
            t.IsTrue(deviceAfter(0, 0, key, false) == 1 && deviceAfter(0, 0, pad, true) == 2 && deviceAfter(0, 0, both, true) == 1,
                     "key or gamepad used; the keyboard wins a tie");
            t.IsTrue(deviceAfter(1, 1, pad, true) == 1 && deviceAfter(0, 1, pad, true) == 0,
                     "player 2's gamepad does not change the device");
            t.IsTrue(deviceAfter(2, 0, none_, true) == 2 && deviceAfter(1, 0, none_, true) == 1,
                     "nothing pressed: the device stays");
            t.IsTrue(deviceAfter(2, 0, none_, false) == 1 && deviceAfter(0, 0, none_, false) == 0,
                     "a gamepad that went away: back to the keyboard; never used one: still none");
        });

        // MKSM: patch 0111: the mouse: its buttons and wheel as keys, its speed on the right stick, when the window
        // takes it
        tc.Run("mouse: bindable buttons and wheel, speed to the right stick, capture steps", [](TestCase &t)
        {
            using namespace PS2PadBindings;
            Binding b;
            t.IsTrue(parse("mouse_left WHEEL_UP x", b) && b.keys.size() == 3 && mouseCode(b.keys[0]) &&
                         b.keys[0] == kMouseFirst && b.keys[1] == kWheelUp && !mouseCode(b.keys[2]) &&
                         format(b) == "MOUSE_LEFT WHEEL_UP X",
                     "mouse names parse as keys and format back");
            t.IsTrue(keyCode("MOUSE_FORWARD") == kMouseFirst + 4 && keyCode("WHEEL_DOWN") == kWheelDown &&
                         !mouseCode(348) && !mouseCode(kWheelDown + 1),
                     "the mouse's codes are past raylib's keys");
            t.IsTrue(reservedKey(299) && !reservedKey(298), "F10 is the window's (the mouse camera)");
            t.IsTrue(debugKeysOn("1") && !debugKeysOn(nullptr) && !debugKeysOn("0") && !debugKeysOn(""),
                     "the function keys only with PS2X_DEBUG_KEYS=1 (patch 0120)");

            // a mouse button bound to an action presses it through compose's keyDown
            struct Fake
            {
                std::vector<int> keys;
                bool keyDown(int k) const { return std::find(keys.begin(), keys.end(), k) != keys.end(); }
                bool padDown(int) const { return false; }
                float axis(int) const { return 0.0f; }
            };
            Map m = defaults();
            parse("MOUSE_RIGHT", m.buttons[L2]);
            Fake f;
            f.keys = {kMouseFirst + 1};
            uint8_t d[32];
            std::memset(d, 0x80, sizeof d);
            Used u;
            int ctx = -1;
            const int noEscape[2] = {-1, -1};
            const uint16_t w = compose(m, false, true, false, noEscape, ctx, f, d, u);
            t.IsTrue((w & kButtons[L2].mask) == 0 && u.key, "a mouse button presses its action and counts as the keyboard");

            // speed to stick
            t.IsTrue(mouseStickByte(0.0f, 1.0f) == 0x80 && mouseStickByte(5.0f, 1.0f) == 0x80, "still or nearly: centre");
            const uint8_t slow = mouseStickByte(50.0f, 1.0f), slowLeft = mouseStickByte(-50.0f, 1.0f);
            t.IsTrue(slow > 0x80 + 25 && slow < 0x80 + 40 && slowLeft < 0x80 - 25, "a slow move lifted past the dead zone, both ways");
            t.IsTrue(mouseStickByte(600.0f, 1.0f) > slow && mouseStickByte(600.0f, 1.0f) < 0xFF, "faster: further");
            t.IsTrue(mouseStickByte(5000.0f, 1.0f) == 0xFF && mouseStickByte(-5000.0f, 1.0f) == 0x01, "fast: the end");
            t.IsTrue(mouseStickByte(600.0f, 2.0f) == 0xFF && mouseStickByte(6.0f, 2.0f) > 0x80, "sensitivity scales the speed");

            // capture steps
            MouseCapture c;
            t.IsTrue(mouseCaptureStep(c, true, true, false, false, false) == 0 && !c.captured, "nothing: nothing");
            t.IsTrue(mouseCaptureStep(c, true, true, false, false, true) == 1 && c.captured, "a click in play takes it");
            t.IsTrue(mouseCaptureStep(c, true, true, true, false, false) == -1 && !c.captured && c.resumeAfterMenu,
                     "a menu gives it back");
            t.IsTrue(mouseCaptureStep(c, true, true, true, false, true) == 0, "a click in a menu does not take it");
            t.IsTrue(mouseCaptureStep(c, true, true, false, false, false) == 1 && c.captured, "the menu closed: taken again");
            t.IsTrue(mouseCaptureStep(c, true, true, false, true, false) == -1 && !c.captured, "F10 gives it back");
            t.IsTrue(mouseCaptureStep(c, true, true, true, false, false) == 0 &&
                         mouseCaptureStep(c, true, true, false, false, false) == 0 && !c.captured,
                     "after F10, a menu closing does not take it");
            t.IsTrue(mouseCaptureStep(c, true, true, false, true, false) == 1 && c.captured, "F10 takes it");
            t.IsTrue(mouseCaptureStep(c, true, false, false, false, false) == -1 && !c.captured && !c.resumeAfterMenu,
                     "the focus lost gives it back");
            t.IsTrue(mouseCaptureStep(c, true, true, false, false, false) == 0 && !c.captured, "and the focus back does not take it");
            t.IsTrue(mouseCaptureStep(c, true, true, true, true, false) == 0 && !c.captured, "F10 in a menu: nothing");
            c.captured = true;
            t.IsTrue(mouseCaptureStep(c, false, true, false, false, true) == -1 && !c.captured &&
                         mouseCaptureStep(c, false, true, false, true, true) == 0,
                     "the mouse camera off: given back, never taken");
        });

        // MKSM: patch 0112: the gamepads of the two ports, Ko-op and Versus with one gamepad
        tc.Run("player 2's gamepad: pad2, pad1, and auto from the game's mode", [](TestCase &t)
        {
            using namespace PS2PadBindings;
            t.IsTrue(player2Named(nullptr) == Player2Auto && player2Named("auto") == Player2Auto &&
                         player2Named("pad2") == Player2SecondPad && player2Named("pad1") == Player2FirstPad,
                     "the setting's names");
            PortPads s;
            int p0 = 9, p1 = 9;
            portPads(Player2FirstPad, s, false, true, p0, p1);
            t.IsTrue(p0 == -1 && p1 == 0, "pad1: player 1 the keyboard alone, player 2 the first gamepad");
            portPads(Player2SecondPad, s, true, false, p0, p1);
            t.IsTrue(p0 == 0 && p1 == 1, "pad2: always the first and the second gamepad");

            s = PortPads{};
            portPads(Player2Auto, s, false, false, p0, p1);
            t.IsTrue(p0 == 0 && p1 == 1, "auto, one player: the first gamepad is player 1's");
            portPads(Player2Auto, s, true, false, p0, p1);
            t.IsTrue(p0 == 1 && p1 == 0, "auto, two players and one gamepad: it plays player 2");
            portPads(Player2Auto, s, true, true, p0, p1);
            t.IsTrue(p0 == 1 && p1 == 0, "a second gamepad connected later joins player 1; the first stays player 2's");
            portPads(Player2Auto, s, false, true, p0, p1);
            t.IsTrue(p0 == 0 && p1 == 1, "one player again: back as it was");
            portPads(Player2Auto, s, true, true, p0, p1);
            t.IsTrue(p0 == 0 && p1 == 1, "two players with two gamepads: one each");
            portPads(Player2Auto, s, true, false, p0, p1);
            t.IsTrue(p0 == 0 && p1 == 1, "the second gamepad gone during the mode: nothing changes hands");
        });
    });
}
