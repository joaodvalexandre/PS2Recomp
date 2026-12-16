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
    int g_player2 = PS2PadBindings::Player2Auto; // MKSM 0112
    std::atomic<bool> g_multiplayer{false};

    // MKSM 0111: the mouse, written by the window's thread (PSPadBackend::windowFrame), read by the pad reads
    std::atomic<bool> g_mouseStale{true};
    std::atomic<bool> g_mouseCaptured{false};
    std::atomic<bool> g_mouseCamera{true};
    std::atomic<uint32_t> g_mouseButtons{0}; // bit n: the code kMouseFirst + n is down
    std::atomic<float> g_mouseSpeedX{0.0f}, g_mouseSpeedY{0.0f};
    std::atomic<float> g_mouseSensitivity{1.0f};
    std::atomic<bool> g_mouseInvertY{false};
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
            g_player2 = PS2PadBindings::player2Named(player2);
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
    g_mouseStale = true;
}

void PSPadBackend::setMultiplayer(bool multiplayer)
{
    g_multiplayer = multiplayer;
}

bool PSPadBackend::mouseCaptured()
{
    return g_mouseCaptured.load();
}

void PSPadBackend::windowFrame()
{
    using namespace PS2PadBindings;
    if (g_mouseStale.exchange(false))
    {
        const MouseSettings m = mouseFromEnvironment();
        g_mouseCamera = m.camera;
        g_mouseSensitivity = m.sensitivity;
        g_mouseInvertY = m.invertY;
    }
    static MouseCapture state;
    static bool swallowLeft = false; // the click that took the mouse presses nothing
    static int skipFrames = 0;       // the jump of the cursor put in the middle
    static int64_t wheelUntil[2] = {0, 0};
    const int64_t now = nowMs();
    const bool camera = g_mouseCamera.load();
    const bool focused = IsWindowFocused();
    const bool menu = now < g_menuUntil.load();
    const bool toggle = PS2PadBindings::debugKeys() && IsKeyPressed(KEY_F10); // MKSM 0120: debugging only
    const bool click = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
    const int step = mouseCaptureStep(state, camera, focused, menu, toggle, click);
    if (step > 0)
    {
        DisableCursor();
        skipFrames = 2;
        swallowLeft = click && !toggle;
    }
    else if (step < 0)
        EnableCursor();
    g_mouseCaptured = state.captured;

    uint32_t buttons = 0;
    if (focused && (state.captured || !camera))
    {
        for (int b = 0; b <= 4; ++b)
            if (IsMouseButtonDown(b))
                buttons |= 1u << b;
        const float wheel = GetMouseWheelMove();
        if (wheel > 0.0f)
            wheelUntil[0] = now + kWheelHoldMs;
        else if (wheel < 0.0f)
            wheelUntil[1] = now + kWheelHoldMs;
    }
    if (swallowLeft)
    {
        if (!IsMouseButtonDown(MOUSE_BUTTON_LEFT))
            swallowLeft = false;
        buttons &= ~1u;
    }
    if (now < wheelUntil[0])
        buttons |= 1u << (kWheelUp - kMouseFirst);
    if (now < wheelUntil[1])
        buttons |= 1u << (kWheelDown - kMouseFirst);
    g_mouseButtons = buttons;

    // the speed over the last 25 ms or more of frames (the mouse reports less often than a fast window draws)
    struct Sample
    {
        double dt;
        float dx, dy;
    };
    static Sample samples[16] = {};
    static int next = 0;
    static double last = 0.0;
    const double t = GetTime();
    const double dt = last > 0.0 ? t - last : 0.0;
    last = t;
    Vector2 delta = GetMouseDelta();
    if (!state.captured || skipFrames > 0)
    {
        if (skipFrames > 0)
            --skipFrames;
        delta = Vector2{0.0f, 0.0f};
    }
    samples[next] = Sample{dt, delta.x, delta.y};
    next = (next + 1) % 16;
    double span = 0.0;
    float dx = 0.0f, dy = 0.0f;
    for (int i = 1; i <= 16 && span < 0.025; ++i)
    {
        const Sample &s = samples[(next - i + 16) % 16];
        span += s.dt;
        dx += s.dx;
        dy += s.dy;
    }
    const bool moving = state.captured && span > 0.001;
    g_mouseSpeedX = moving ? static_cast<float>(dx / span) : 0.0f;
    g_mouseSpeedY = moving ? static_cast<float>(dy / span) : 0.0f;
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
    // MKSM 0112: which gamepad this port reads
    static PS2PadBindings::PortPads portState;
    int pads[2] = {0, 1};
    const bool multiplayer = g_multiplayer.load();
    const bool wasFirstToPlayer2 = portState.firstPadToPlayer2;
    PS2PadBindings::portPads(g_player2, portState, multiplayer, IsGamepadAvailable(1), pads[0], pads[1]);
    if (portState.firstPadToPlayer2 != wasFirstToPlayer2)
        std::fprintf(stderr, portState.firstPadToPlayer2
                                 ? "[pad] two players with one gamepad: the gamepad plays player 2, player 1 the keyboard\n"
                                 : "[pad] one player again: the first gamepad plays player 1\n");
    const int gamepad = port < 2 ? pads[port] : port;
    const bool useGamepad = gamepad >= 0 && IsGamepadAvailable(gamepad);

    struct RaylibSource
    {
        int gamepad;
        bool keyDown(int key) const
        {
            if (PS2PadBindings::mouseCode(key)) // MKSM 0111
                return (g_mouseButtons.load() >> (key - PS2PadBindings::kMouseFirst)) & 1u;
            return IsKeyDown(key);
        }
        bool padDown(int button) const { return IsGamepadButtonDown(gamepad, button); }
        float axis(int which) const
        {
            static constexpr int axes[4] = {GAMEPAD_AXIS_LEFT_X, GAMEPAD_AXIS_LEFT_Y, GAMEPAD_AXIS_RIGHT_X,
                                            GAMEPAD_AXIS_RIGHT_Y};
            return GetGamepadAxisMovement(gamepad, axes[which]);
        }
    };
    static int escapeContext = -1; // MKSM: Esc opening the pause menu is not also its Back once the menu is up
    RaylibSource source{gamepad};
    PS2PadBindings::Used used;
    const uint16_t btns = PS2PadBindings::compose(bindings, menu, keyboard, useGamepad, g_escapeButton, escapeContext,
                                                  source, data, used);

    // MKSM 0111: the mouse's movement turns the camera (the right stick), in play, on player 1's port
    if (keyboard && !menu && g_mouseCaptured.load())
    {
        const float sensitivity = g_mouseSensitivity.load();
        const float speedY = g_mouseSpeedY.load();
        const uint8_t x = PS2PadBindings::mouseStickByte(g_mouseSpeedX.load(), sensitivity);
        const uint8_t y = PS2PadBindings::mouseStickByte(g_mouseInvertY.load() ? -speedY : speedY, sensitivity);
        if (x != kPadStickCenter || y != kPadStickCenter)
        {
            data[4] = x;
            data[5] = y;
            used.key = true;
        }
    }

    // MKSM 0110: only player 1's port says which device is in use (player 2's gamepad is not the prompts' device);
    // a gamepad that went away leaves the keyboard
    const int before = g_lastDevice.load();
    const int after = PS2PadBindings::deviceAfter(before, port, used, useGamepad);
    if (after != before)
    {
        g_lastDevice = after;
        if (after == static_cast<int>(InputDevice::Gamepad))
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
