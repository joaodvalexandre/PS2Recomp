// MKSM: PS2X_PAD_SCRIPT and PS2X_HOST_PAD, see runtime/ps2_pad_script.h

#include "runtime/ps2_pad_script.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace ps2_stubs
{
    void setPadOverrideState(uint16_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry);
    void clearPadOverrideState();
    void setPadPortOverrideState(int port, uint16_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry);
    void clearPadPortOverrideState(int port);
}

namespace
{
    bool hostPadDisabled()
    {
        return ps2PadHostDisabled(std::getenv("PS2X_HOST_PAD"));
    }

    void releasePad()
    {
        if (hostPadDisabled())
            ps2_stubs::setPadOverrideState(0xFFFFu, 0x80, 0x80, 0x80, 0x80);
        else
            ps2_stubs::clearPadOverrideState();
    }

    void padScriptLoop(std::vector<Ps2PadPress> script)
    {
        const auto start = std::chrono::steady_clock::now();
        const auto elapsed = [&start]
        { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
        double releasedAt = -1.0;
        for (const Ps2PadPress &press : script)
        {
            // a tenth of a second released between presses at least, so that each one is a new press
            const double when = std::max(press.at, releasedAt + 0.1);
            while (elapsed() < when)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const double pressedAt = elapsed();
            if (press.port >= 0)
                ps2_stubs::setPadPortOverrideState(press.port, static_cast<uint16_t>(0xFFFFu & ~press.mask), press.lx,
                                                   press.ly, 0x80, 0x80);
            else
                ps2_stubs::setPadOverrideState(static_cast<uint16_t>(0xFFFFu & ~press.mask), press.lx, press.ly, 0x80, 0x80);
            std::fprintf(stderr, "[ps2x-pad] t=%.1f s: buttons 0x%04X stick %02X,%02X held for %.2f s%s%s\n", pressedAt,
                         press.mask, press.lx, press.ly, press.hold, press.port >= 0 ? " on port 2" : "",
                         when > press.at + 0.05 ? " (late: the press before was still held)" : "");
            while (elapsed() < pressedAt + press.hold)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (press.port >= 0)
                ps2_stubs::clearPadPortOverrideState(press.port);
            else
                releasePad();
            releasedAt = elapsed();
        }
    }
}

void ps2StartPadScript()
{
    if (hostPadDisabled())
    {
        releasePad();
        std::fprintf(stderr, "[ps2x-pad] the real controller and keyboard are ignored (PS2X_HOST_PAD=0)\n");
    }
    const char *list = std::getenv("PS2X_PAD_SCRIPT");
    if (!list || !*list)
        return;
    std::vector<std::string> problems;
    std::vector<Ps2PadPress> script = ps2ParsePadScript(list, &problems);
    for (const std::string &problem : problems)
        std::fprintf(stderr, "[ps2x-pad] %s\n", problem.c_str());
    if (script.empty())
        return;
    std::thread(padScriptLoop, script).detach();
    std::fprintf(stderr, "[ps2x-pad] %u scripted press(es)\n", static_cast<unsigned>(script.size()));
}
