#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include "runtime/ps2_pad_bindings.h" // MKSM
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;
}

// MKSM: the bindings of ps2_pad_bindings.h (PS2X_PAD_<BUTTON>, read again after reloadBindings()); the keyboard and the
// gamepad press together; while a menu is open (markMenu() in the last 250 ms) the menu bindings apply; player 1 (port 0) has the keyboard and the first gamepad, player 2 (port 1) the second
// gamepad (PS2X_PAD_PLAYER2=pad1: the first gamepad, player 1 keeping the keyboard alone).
static_assert(KEY_SPACE == 32 && KEY_A == 65 && KEY_ESCAPE == 256 && KEY_F1 == 290 && KEY_KP_0 == 320 &&
                  KEY_LEFT_SHIFT == 340 && KEY_KB_MENU == 348,
              "ps2_pad_bindings.h's key codes are raylib's");
static_assert(GAMEPAD_BUTTON_LEFT_FACE_UP == 1 && GAMEPAD_BUTTON_RIGHT_FACE_DOWN == 7 &&
                  GAMEPAD_BUTTON_LEFT_TRIGGER_1 == 9 && GAMEPAD_BUTTON_MIDDLE_RIGHT == 15 &&
                  GAMEPAD_BUTTON_RIGHT_THUMB == 17,
              "ps2_pad_bindings.h's gamepad codes are raylib's");

namespace
{
    using PS2PadBindings::kButtons;
    static_assert(kButtons[PS2PadBindings::Up].mask == PAD_UP && kButtons[PS2PadBindings::Down].mask == PAD_DOWN &&
                      kButtons[PS2PadBindings::Left].mask == PAD_LEFT && kButtons[PS2PadBindings::Right].mask == PAD_RIGHT &&
                      kButtons[PS2PadBindings::Cross].mask == PAD_CROSS && kButtons[PS2PadBindings::Circle].mask == PAD_CIRCLE &&
                      kButtons[PS2PadBindings::Square].mask == PAD_SQUARE &&
                      kButtons[PS2PadBindings::Triangle].mask == PAD_TRIANGLE && kButtons[PS2PadBindings::L1].mask == PAD_L1 &&
                      kButtons[PS2PadBindings::R1].mask == PAD_R1 && kButtons[PS2PadBindings::L2].mask == PAD_L2 &&
                      kButtons[PS2PadBindings::R2].mask == PAD_R2 && kButtons[PS2PadBindings::L3].mask == PAD_L3 &&
                      kButtons[PS2PadBindings::R3].mask == PAD_R3 && kButtons[PS2PadBindings::Start].mask == PAD_START &&
                      kButtons[PS2PadBindings::Select].mask == PAD_SELECT,
                  "the bindings' masks are the pad's");

    std::atomic<bool> g_bindingsStale{true};
    std::mutex g_bindingsMutex;
    PS2PadBindings::Map g_bindings;
    PS2PadBindings::Map g_menuBindings;
    std::atomic<int64_t> g_menuUntil{0};
    std::atomic<int> g_lastDevice{0}; // PSPadBackend::InputDevice
    std::mutex g_gamepadNameMutex;
    std::string g_lastGamepadName;

    int64_t nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    bool g_player2FirstPad = false;
    int g_escapeButton[2] = {-1, -1}; // MKSM 0099: in play, in menus

    const PS2PadBindings::Map &currentBindings(bool menu)
    {
        if (g_bindingsStale.exchange(false))
        {
            std::string problems;
            PS2PadBindings::Map map = PS2PadBindings::fromEnvironment(&problems);
            PS2PadBindings::Map menu = PS2PadBindings::menuFromEnvironment(map, &problems);
            const char *player2 = std::getenv("PS2X_PAD_PLAYER2");
            std::lock_guard<std::mutex> lock(g_bindingsMutex);
            g_bindings = map;
            g_menuBindings = menu;
            g_player2FirstPad = player2 && std::strcmp(player2, "pad1") == 0;
            g_escapeButton[0] = PS2PadBindings::buttonNamed(std::getenv("PS2X_PAD_ESCAPE"));
            g_escapeButton[1] = PS2PadBindings::buttonNamed(std::getenv("PS2X_PAD_MENU_ESCAPE"));
            if (!problems.empty())
                std::fprintf(stderr, "[pad] bindings not understood, defaults kept: %s\n", problems.c_str());
        }
        return menu ? g_menuBindings : g_bindings;
    }
}

void PSPadBackend::reloadBindings()
{
    g_bindingsStale = true;
}

PSPadBackend::InputDevice PSPadBackend::lastInputDevice()
{
    return static_cast<InputDevice>(g_lastDevice.load());
}

std::string PSPadBackend::lastGamepadName()
{
    std::lock_guard<std::mutex> lock(g_gamepadNameMutex);
    return g_lastGamepadName;
}

void PSPadBackend::markMenu()
{
    g_menuUntil = nowMs() + 250;
}

bool PSPadBackend::readState(int port, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    const bool menu = nowMs() < g_menuUntil.load();
    const PS2PadBindings::Map &bindings = currentBindings(menu);
    const bool keyboard = port == 0;
    const int gamepad = port == 0 ? (g_player2FirstPad ? -1 : 0) : (g_player2FirstPad ? 0 : port);
    const bool useGamepad = gamepad >= 0 && IsGamepadAvailable(gamepad);

    uint16_t btns = 0xFFFFu;
    bool keyUsed = false, padUsed = false; // MKSM: the device used last
    for (int i = 0; i < PS2PadBindings::Count; ++i)
    {
        const PS2PadBindings::Binding &b = bindings.buttons[i];
        bool down = false;
        if (keyboard)
            for (int key : b.keys)
                if (IsKeyDown(key))
                    down = keyUsed = true;
        if (useGamepad)
            for (int button : b.pads)
                if (IsGamepadButtonDown(gamepad, button))
                    down = padUsed = true;
        if (down)
            btns &= static_cast<uint16_t>(~PS2PadBindings::kButtons[i].mask);
    }

    if (useGamepad)
    {
        float lx = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_X);
        float ly = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_Y);
        float rx = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_X);
        float ry = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_Y);
        data[6] = static_cast<uint8_t>(128 + lx * 127);
        data[7] = static_cast<uint8_t>(128 + ly * 127);
        data[4] = static_cast<uint8_t>(128 + rx * 127);
        data[5] = static_cast<uint8_t>(128 + ry * 127);
        padUsed = padUsed || lx * lx + ly * ly > 0.25f || rx * rx + ry * ry > 0.25f;
    }

    // MKSM: Esc, a key of its own (ps2_pad_bindings.h kEscapeKey); held, it keeps the button of the place it was
    // pressed in (Esc opening the pause menu is not also its Back once the menu is up)
    if (keyboard)
    {
        static int escapeContext = -1;
        if (!IsKeyDown(KEY_ESCAPE))
            escapeContext = -1;
        else
        {
            if (escapeContext < 0)
                escapeContext = menu ? 1 : 0;
            if (g_escapeButton[escapeContext] >= 0)
                btns &= static_cast<uint16_t>(~PS2PadBindings::kButtons[g_escapeButton[escapeContext]].mask);
        }
    }

    // MKSM: keys that push a stick (PS2X_PAD_<STICK>), in play only; opposite directions together leave it
    for (int i = 0; i < PS2PadBindings::StickCount && !menu; i += 2)
    {
        bool pushed[2] = {false, false};
        for (int side = 0; side < 2; ++side)
        {
            const PS2PadBindings::Binding &b = bindings.sticks[i + side];
            if (keyboard)
                for (int key : b.keys)
                    if (IsKeyDown(key))
                        pushed[side] = keyUsed = true;
            if (useGamepad)
                for (int button : b.pads)
                    pushed[side] = pushed[side] || IsGamepadButtonDown(gamepad, button);
        }
        if (pushed[0] != pushed[1])
        {
            const PS2PadBindings::StickInfo &stick = PS2PadBindings::kSticks[i + (pushed[0] ? 0 : 1)];
            data[stick.byte] = stick.value;
        }
    }

    if (keyboard && IsKeyDown(KEY_ESCAPE))
        keyUsed = true;
    if (keyUsed)
        g_lastDevice = static_cast<int>(InputDevice::Keyboard);
    else if (padUsed)
    {
        if (g_lastDevice.exchange(static_cast<int>(InputDevice::Gamepad)) != static_cast<int>(InputDevice::Gamepad))
        {
            const char *name = GetGamepadName(gamepad);
            std::lock_guard<std::mutex> lock(g_gamepadNameMutex);
            g_lastGamepadName = name ? name : "";
        }
    }

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}
