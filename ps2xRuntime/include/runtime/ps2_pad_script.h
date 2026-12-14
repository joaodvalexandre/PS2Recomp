#pragma once

// MKSM: a scripted pad for test runs (PS2X_PAD_SCRIPT) and the switch that ignores the real controller and keyboard
// (PS2X_HOST_PAD=0). The parser has no dependencies, so the tests run it without a window.
//
// PS2X_PAD_SCRIPT=<seconds>:<buttons>[:<hold>],...  presses pad buttons at the given times after start: a host thread
// sets the pad override for the hold time (0.08 s by default: a longer hold repeats in menus), and the keyboard and
// gamepad work as usual in between. Buttons are joined with '+': cross, circle, square, triangle, start, select, up,
// down, left, right, l1, l2, r1, r2, l3, r3, and the left stick pushed all the way: lup, ldown, lleft, lright (some
// dialogs, such as the memory card ones, move their cursor with the stick only). A press ending in @2 is made on the
// second pad port only; the others reach both ports, as the keyboard does.
// Example: PS2X_PAD_SCRIPT=40:cross,50:start:0.5

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

struct Ps2PadPress
{
    double at = 0.0;
    int port = -1; // -1: every port
    double hold = 0.08;
    uint16_t mask = 0u;
    uint8_t lx = 0x80;
    uint8_t ly = 0x80;
};

inline std::vector<std::string> ps2PadScriptSplit(const std::string &text, char separator)
{
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= text.size())
    {
        const size_t end = text.find(separator, start);
        parts.push_back(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return parts;
}

inline uint16_t ps2PadScriptButtonMask(const std::string &name)
{
    static const std::pair<const char *, uint16_t> kButtons[] = {
        {"select", 1u << 0},    {"l3", 1u << 1},       {"r3", 1u << 2},     {"start", 1u << 3},
        {"up", 1u << 4},        {"right", 1u << 5},    {"down", 1u << 6},   {"left", 1u << 7},
        {"l2", 1u << 8},        {"r2", 1u << 9},       {"l1", 1u << 10},    {"r1", 1u << 11},
        {"triangle", 1u << 12}, {"circle", 1u << 13},  {"cross", 1u << 14}, {"square", 1u << 15},
    };
    for (const auto &button : kButtons)
    {
        if (name == button.first)
            return button.second;
    }
    return 0u;
}

inline bool ps2PadScriptStick(const std::string &name, Ps2PadPress &press)
{
    if (name == "lup")
        press.ly = 0x00;
    else if (name == "ldown")
        press.ly = 0xFF;
    else if (name == "lleft")
        press.lx = 0x00;
    else if (name == "lright")
        press.lx = 0xFF;
    else
        return false;
    return true;
}

// The presses sorted by time; what could not be read goes to `problems` (one line each) when given.
inline std::vector<Ps2PadPress> ps2ParsePadScript(const std::string &list, std::vector<std::string> *problems = nullptr)
{
    std::vector<Ps2PadPress> script;
    for (const std::string &item : ps2PadScriptSplit(list, ','))
    {
        const std::vector<std::string> fields = ps2PadScriptSplit(item, ':');
        if (fields.size() < 2 || fields.size() > 3)
        {
            if (!item.empty() && problems)
                problems->push_back("ignored '" + item + "'");
            continue;
        }
        Ps2PadPress press;
        press.at = std::atof(fields[0].c_str());
        std::string buttons = fields[1];
        if (const size_t at = buttons.find("@2"); at != std::string::npos)
        {
            press.port = 1;
            buttons.erase(at);
        }
        if (fields.size() == 3)
            press.hold = std::atof(fields[2].c_str());
        bool stick = false;
        for (const std::string &name : ps2PadScriptSplit(buttons, '+'))
        {
            if (ps2PadScriptStick(name, press))
            {
                stick = true;
                continue;
            }
            const uint16_t mask = ps2PadScriptButtonMask(name);
            if (mask == 0u && problems)
                problems->push_back("unknown button '" + name + "'");
            press.mask = static_cast<uint16_t>(press.mask | mask);
        }
        if (press.mask != 0u || stick)
            script.push_back(press);
    }
    std::stable_sort(script.begin(), script.end(), [](const Ps2PadPress &a, const Ps2PadPress &b) { return a.at < b.at; });
    return script;
}

// PS2X_HOST_PAD=0: the game ignores the real controller and keyboard (a script still presses), so that a test run in
// the background is not driven by a controller used in another program.
inline bool ps2PadHostDisabled(const char *setting)
{
    return setting != nullptr && setting[0] == '0' && setting[1] == '\0';
}

// Reads PS2X_HOST_PAD and PS2X_PAD_SCRIPT; starts the host thread that presses the script. Called by
// PS2Runtime::run().
void ps2StartPadScript();
