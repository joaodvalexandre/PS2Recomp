#ifndef PS2_PAD_BINDINGS_H
#define PS2_PAD_BINDINGS_H

// MKSM: the keys and gamepad buttons that press each button of the PS2 pad (ps2_pad.cpp), remappable: each button's
// binding is a list of names, from PS2X_PAD_<BUTTON> (PS2X_PAD_CROSS="X SPACE PAD_SOUTH"), the defaults otherwise.
// Key names are raylib's KEY_ names without the prefix (X, SPACE, LEFT_SHIFT, KP_0, F5); gamepad buttons are named
// by position, PAD_SOUTH, PAD_EAST, PAD_WEST, PAD_NORTH (the face buttons: cross, circle, square, triangle on a
// PlayStation pad, A, B, X, Y on an Xbox pad), PAD_UP/DOWN/LEFT/RIGHT (the d-pad), PAD_L1, PAD_R1, PAD_L2, PAD_R2,
// PAD_L3, PAD_R3, PAD_SELECT, PAD_START. "none" binds nothing. The codes are raylib's KeyboardKey and GamepadButton
// values (checked against raylib in ps2_pad.cpp); no raylib header is needed here, so the launcher shares the table.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace PS2PadBindings
{
    enum Button
    {
        Up, Down, Left, Right, Cross, Circle, Square, Triangle, L1, R1, L2, R2, L3, R3, Start, Select, Count
    };

    struct ButtonInfo
    {
        const char *name;        // the settings' name (controls.<name>)
        const char *label;       // shown to the player
        const char *environment; // PS2X_PAD_<NAME>
        uint16_t mask;           // in the pad's button word (active low)
        const char *defaults;
        const char *menuDefaults = nullptr; // MKSM 0098: in menus, when not the same (menuFromEnvironment)
    };

    inline constexpr ButtonInfo kButtons[Count] = {
        {"up", "Up", "PS2X_PAD_UP", 0x0010, "UP PAD_UP", "UP W PAD_UP"},
        {"down", "Down", "PS2X_PAD_DOWN", 0x0040, "DOWN PAD_DOWN", "DOWN S PAD_DOWN"},
        {"left", "Left", "PS2X_PAD_LEFT", 0x0080, "LEFT PAD_LEFT", "LEFT A PAD_LEFT"},
        {"right", "Right", "PS2X_PAD_RIGHT", 0x0020, "RIGHT PAD_RIGHT", "RIGHT D PAD_RIGHT"},
        {"cross", "Cross", "PS2X_PAD_CROSS", 0x4000, "X SPACE PAD_SOUTH"},
        {"circle", "Circle", "PS2X_PAD_CIRCLE", 0x2000, "C PAD_EAST"},
        {"square", "Square", "PS2X_PAD_SQUARE", 0x8000, "Z KP_0 PAD_WEST"},
        {"triangle", "Triangle", "PS2X_PAD_TRIANGLE", 0x1000, "V KP_1 PAD_NORTH"},
        {"l1", "L1", "PS2X_PAD_L1", 0x0400, "Q PAD_L1"},
        {"r1", "R1", "PS2X_PAD_R1", 0x0800, "E PAD_R1"},
        {"l2", "L2", "PS2X_PAD_L2", 0x0100, "LEFT_SHIFT PAD_L2"},
        {"r2", "R2", "PS2X_PAD_R2", 0x0200, "RIGHT_SHIFT PAD_R2"},
        {"l3", "L3", "PS2X_PAD_L3", 0x0002, "PAD_L3"},
        {"r3", "R3", "PS2X_PAD_R3", 0x0004, "PAD_R3"},
        {"start", "Start", "PS2X_PAD_START", 0x0008, "ENTER PAD_START"},
        {"select", "Select", "PS2X_PAD_SELECT", 0x0001, "TAB PAD_SELECT"},
    };

    // MKSM 0098: keys (or gamepad buttons) that push a stick to its end in one direction, PS2X_PAD_<STICK>; a
    // gamepad's own sticks always count. In the pad's data, bytes 4, 5 the right stick (x, y), 6, 7 the left; 0x00
    // is up or left, 0xFF down or right. Not applied while a menu is open (its d-pad bindings move there).
    enum Stick
    {
        LeftStickUp, LeftStickDown, LeftStickLeft, LeftStickRight,
        RightStickUp, RightStickDown, RightStickLeft, RightStickRight, StickCount
    };

    struct StickInfo
    {
        const char *name;
        const char *environment;
        int byte;      // in the pad's data
        uint8_t value; // the stick's end
        const char *defaults;
    };

    inline constexpr StickInfo kSticks[StickCount] = {
        {"lstick_up", "PS2X_PAD_LSTICK_UP", 7, 0x00, "W"},
        {"lstick_down", "PS2X_PAD_LSTICK_DOWN", 7, 0xFF, "S"},
        {"lstick_left", "PS2X_PAD_LSTICK_LEFT", 6, 0x00, "A"},
        {"lstick_right", "PS2X_PAD_LSTICK_RIGHT", 6, 0xFF, "D"},
        {"rstick_up", "PS2X_PAD_RSTICK_UP", 5, 0x00, "I"},
        {"rstick_down", "PS2X_PAD_RSTICK_DOWN", 5, 0xFF, "K"},
        {"rstick_left", "PS2X_PAD_RSTICK_LEFT", 4, 0x00, "J"},
        {"rstick_right", "PS2X_PAD_RSTICK_RIGHT", 4, 0xFF, "L"},
    };

    struct Name
    {
        const char *name;
        int code;
    };

    // raylib's KeyboardKey values
    inline constexpr Name kKeys[] = {
        {"SPACE", 32}, {"APOSTROPHE", 39}, {"COMMA", 44}, {"MINUS", 45}, {"PERIOD", 46}, {"SLASH", 47},
        {"ZERO", 48}, {"ONE", 49}, {"TWO", 50}, {"THREE", 51}, {"FOUR", 52}, {"FIVE", 53}, {"SIX", 54},
        {"SEVEN", 55}, {"EIGHT", 56}, {"NINE", 57}, {"SEMICOLON", 59}, {"EQUAL", 61},
        {"A", 65}, {"B", 66}, {"C", 67}, {"D", 68}, {"E", 69}, {"F", 70}, {"G", 71}, {"H", 72}, {"I", 73}, {"J", 74},
        {"K", 75}, {"L", 76}, {"M", 77}, {"N", 78}, {"O", 79}, {"P", 80}, {"Q", 81}, {"R", 82}, {"S", 83}, {"T", 84},
        {"U", 85}, {"V", 86}, {"W", 87}, {"X", 88}, {"Y", 89}, {"Z", 90},
        {"LEFT_BRACKET", 91}, {"BACKSLASH", 92}, {"RIGHT_BRACKET", 93}, {"GRAVE", 96},
        {"ESCAPE", 256}, {"ENTER", 257}, {"TAB", 258}, {"BACKSPACE", 259}, {"INSERT", 260}, {"DELETE", 261},
        {"RIGHT", 262}, {"LEFT", 263}, {"DOWN", 264}, {"UP", 265}, {"PAGE_UP", 266}, {"PAGE_DOWN", 267},
        {"HOME", 268}, {"END", 269}, {"CAPS_LOCK", 280}, {"SCROLL_LOCK", 281}, {"NUM_LOCK", 282},
        {"PRINT_SCREEN", 283}, {"PAUSE", 284},
        {"F1", 290}, {"F2", 291}, {"F3", 292}, {"F4", 293}, {"F5", 294}, {"F6", 295}, {"F7", 296}, {"F8", 297},
        {"F9", 298}, {"F10", 299}, {"F11", 300}, {"F12", 301},
        {"KP_0", 320}, {"KP_1", 321}, {"KP_2", 322}, {"KP_3", 323}, {"KP_4", 324}, {"KP_5", 325}, {"KP_6", 326},
        {"KP_7", 327}, {"KP_8", 328}, {"KP_9", 329}, {"KP_DECIMAL", 330}, {"KP_DIVIDE", 331},
        {"KP_MULTIPLY", 332}, {"KP_SUBTRACT", 333}, {"KP_ADD", 334}, {"KP_ENTER", 335}, {"KP_EQUAL", 336},
        {"LEFT_SHIFT", 340}, {"LEFT_CONTROL", 341}, {"LEFT_ALT", 342}, {"LEFT_SUPER", 343},
        {"RIGHT_SHIFT", 344}, {"RIGHT_CONTROL", 345}, {"RIGHT_ALT", 346}, {"RIGHT_SUPER", 347}, {"KB_MENU", 348},
        // MKSM 0111: the mouse's buttons and wheel (kMouseFirst)
        {"MOUSE_LEFT", 1000}, {"MOUSE_RIGHT", 1001}, {"MOUSE_MIDDLE", 1002}, {"MOUSE_BACK", 1003},
        {"MOUSE_FORWARD", 1004}, {"WHEEL_UP", 1010}, {"WHEEL_DOWN", 1011},
    };

    // MKSM 0111: the mouse's buttons and wheel bind as keys, by the names above; their codes are past raylib's keys
    // (IsKeyDown never sees them): kMouseFirst + raylib's MouseButton (0 left, 1 right, 2 middle, 3 and 4 the side
    // buttons, back and forward), and the wheel turned up or down, which holds its button for kWheelHoldMs. They press
    // only while the game has the mouse (PSPadBackend::windowFrame), or always while the mouse camera is off.
    inline constexpr int kMouseFirst = 1000;
    inline constexpr int kWheelUp = 1010, kWheelDown = 1011;
    inline constexpr int kWheelHoldMs = 100;
    inline bool mouseCode(int code) { return code >= kMouseFirst && code <= kWheelDown; }

    // raylib's GamepadButton values
    inline constexpr Name kPadButtons[] = {
        {"PAD_UP", 1}, {"PAD_RIGHT", 2}, {"PAD_DOWN", 3}, {"PAD_LEFT", 4},
        {"PAD_NORTH", 5}, {"PAD_EAST", 6}, {"PAD_SOUTH", 7}, {"PAD_WEST", 8},
        {"PAD_L1", 9}, {"PAD_L2", 10}, {"PAD_R1", 11}, {"PAD_R2", 12},
        {"PAD_SELECT", 13}, {"PAD_START", 15}, {"PAD_L3", 16}, {"PAD_R3", 17},
    };

    // F-keys the window keeps for itself (F1 debug panel, F2 settings overlay, F3 frame panel, F4 aspect, F10 the
    // mouse camera (MKSM 0111), F11 fullscreen): bindable, but the launcher warns about them. MKSM 0120: they are
    // for debugging only, see debugKeys
    inline bool reservedKey(int code)
    {
        return code == 290 || code == 291 || code == 292 || code == 293 || code == 299 || code == 300;
    }

    // MKSM 0120: the window's function keys do something only for debugging, with PS2X_DEBUG_KEYS=1 (a player's game
    // has none; the F1 panel also needs PS2X_DEBUG_PANEL)
    inline bool debugKeysOn(const char *value) { return value && std::strcmp(value, "1") == 0; }
    inline bool debugKeys()
    {
        static const bool on = debugKeysOn(std::getenv("PS2X_DEBUG_KEYS"));
        return on;
    }

    // MKSM 0099: Esc is no binding's: it does not close the window, and presses the button PS2X_PAD_ESCAPE names in
    // play and PS2X_PAD_MENU_ESCAPE in menus (a button's name, SELECT, TRIANGLE; unset: nothing). A binding that names
    // it leaves it out.
    inline constexpr int kEscapeKey = 256;

    // a button by its name (any case), -1 for none
    inline int buttonNamed(const char *name)
    {
        if (!name)
            return -1;
        std::string upper = name;
        for (char &c : upper)
            c = char(std::toupper(static_cast<unsigned char>(c)));
        for (int i = 0; i < Count; ++i)
        {
            std::string candidate = kButtons[i].name;
            for (char &c : candidate)
                c = char(std::toupper(static_cast<unsigned char>(c)));
            if (candidate == upper)
                return i;
        }
        return -1;
    }

    template <size_t N>
    inline int codeOf(const Name (&table)[N], const std::string &name)
    {
        for (const Name &n : table)
            if (name == n.name)
                return n.code;
        return -1;
    }

    template <size_t N>
    inline const char *nameOf(const Name (&table)[N], int code)
    {
        for (const Name &n : table)
            if (n.code == code)
                return n.name;
        return nullptr;
    }

    inline int keyCode(const std::string &name) { return codeOf(kKeys, name); }
    inline int padCode(const std::string &name) { return codeOf(kPadButtons, name); }
    inline const char *keyName(int code) { return nameOf(kKeys, code); }
    inline const char *padName(int code) { return nameOf(kPadButtons, code); }

    struct Binding
    {
        std::vector<int> keys;
        std::vector<int> pads;
        bool operator==(const Binding &o) const { return keys == o.keys && pads == o.pads; }
    };

    // "X SPACE PAD_SOUTH" (spaces or commas between, any case; "none" or empty: nothing); false for an unknown name,
    // the names before it kept
    inline bool parse(const std::string &text, Binding &out, std::string *bad = nullptr)
    {
        out = Binding{};
        std::string spaced = text;
        for (char &c : spaced)
            c = c == ',' ? ' ' : char(std::toupper(static_cast<unsigned char>(c)));
        std::istringstream in(spaced);
        std::string word;
        while (in >> word)
        {
            if (word == "NONE")
                continue;
            if (const int key = keyCode(word); key >= 0)
            {
                if (key == kEscapeKey) // MKSM 0099: reserved
                    continue;
                if (std::find(out.keys.begin(), out.keys.end(), key) == out.keys.end())
                    out.keys.push_back(key);
            }
            else if (const int pad = padCode(word); pad >= 0)
            {
                if (std::find(out.pads.begin(), out.pads.end(), pad) == out.pads.end())
                    out.pads.push_back(pad);
            }
            else
            {
                if (bad)
                    *bad = word;
                return false;
            }
        }
        return true;
    }

    inline std::string format(const Binding &b)
    {
        std::string out;
        for (int k : b.keys)
            if (const char *n = keyName(k))
                out += (out.empty() ? "" : " ") + std::string(n);
        for (int p : b.pads)
            if (const char *n = padName(p))
                out += (out.empty() ? "" : " ") + std::string(n);
        return out.empty() ? "none" : out;
    }

    struct Map
    {
        Binding buttons[Count];
        Binding sticks[StickCount]; // MKSM 0098
    };

    inline Map defaults()
    {
        Map m;
        for (int i = 0; i < Count; ++i)
            parse(kButtons[i].defaults, m.buttons[i]);
        for (int i = 0; i < StickCount; ++i)
            parse(kSticks[i].defaults, m.sticks[i]);
        return m;
    }

    // From PS2X_PAD_<BUTTON>; a button whose variable is unset or does not parse keeps its default (the bad name in
    // problems).
    inline void bindingFromEnvironment(const char *variable, Binding &binding, std::string *problems)
    {
        const char *v = std::getenv(variable);
        if (!v)
            return;
        Binding b;
        std::string bad;
        if (parse(v, b, &bad))
            binding = b;
        else if (problems)
            *problems += std::string(problems->empty() ? "" : ", ") + variable + ": " + bad;
    }

    inline Map fromEnvironment(std::string *problems = nullptr)
    {
        Map m = defaults();
        for (int i = 0; i < Count; ++i)
            bindingFromEnvironment(kButtons[i].environment, m.buttons[i], problems);
        for (int i = 0; i < StickCount; ++i)
            bindingFromEnvironment(kSticks[i].environment, m.sticks[i], problems);
        return m;
    }

    // MKSM: menus have bindings of their own, used while the game says a menu is open (PSPadBackend::markMenu): the
    // d-pad and the four face buttons, from PS2X_PAD_MENU_<BUTTON> (the same defaults as the gameplay's, menuDefaults
    // where given); the other buttons keep their gameplay binding in menus too.
    inline bool menuButton(int button) { return button >= Up && button <= Triangle; }

    inline std::string menuEnvironment(int button)
    {
        return std::string("PS2X_PAD_MENU_") + (kButtons[button].environment + std::strlen("PS2X_PAD_"));
    }

    inline Map menuFromEnvironment(const Map &gameplay, std::string *problems = nullptr)
    {
        Map m = gameplay;
        for (int i = 0; i < Count; ++i)
        {
            if (!menuButton(i))
                continue;
            parse(kButtons[i].menuDefaults ? kButtons[i].menuDefaults : kButtons[i].defaults, m.buttons[i]);
            bindingFromEnvironment(menuEnvironment(i).c_str(), m.buttons[i], problems);
        }
        return m;
    }

    // MKSM 0110: what PSPadBackend::readState does with the keys and the gamepad, apart from raylib so that a test
    // can drive it. Source: keyDown(key), padDown(button), axis(0..3: left x, left y, right x, right y, -1..1).
    // data is the pad's 32 bytes (the caller fills 0, 1 and the sticks' centres first); escapeContext is -1 while Esc
    // is up, else 0 (pressed in play) or 1 (in a menu) and is kept by the caller between reads; escapeButtons are the
    // buttons Esc presses in play and in menus (-1: nothing). Returns the buttons word (active low).
    struct Used
    {
        bool key = false, pad = false;
    };

    template <class Source>
    inline uint16_t compose(const Map &bindings, bool menu, bool keyboard, bool useGamepad, const int escapeButtons[2],
                            int &escapeContext, Source &src, uint8_t *data, Used &used)
    {
        uint16_t btns = 0xFFFFu;
        for (int i = 0; i < Count; ++i)
        {
            const Binding &b = bindings.buttons[i];
            bool down = false;
            if (keyboard)
                for (int key : b.keys)
                    if (src.keyDown(key))
                        down = used.key = true;
            if (useGamepad)
                for (int button : b.pads)
                    if (src.padDown(button))
                        down = used.pad = true;
            if (down)
                btns &= static_cast<uint16_t>(~kButtons[i].mask);
        }

        if (useGamepad)
        {
            const float lx = src.axis(0), ly = src.axis(1), rx = src.axis(2), ry = src.axis(3);
            data[6] = static_cast<uint8_t>(128 + lx * 127);
            data[7] = static_cast<uint8_t>(128 + ly * 127);
            data[4] = static_cast<uint8_t>(128 + rx * 127);
            data[5] = static_cast<uint8_t>(128 + ry * 127);
            used.pad = used.pad || lx * lx + ly * ly > 0.25f || rx * rx + ry * ry > 0.25f;
        }

        // Esc: a key of its own; held, it keeps the button of the place it was pressed in
        if (keyboard)
        {
            if (!src.keyDown(kEscapeKey))
                escapeContext = -1;
            else
            {
                if (escapeContext < 0)
                    escapeContext = menu ? 1 : 0;
                if (escapeButtons[escapeContext] >= 0)
                    btns &= static_cast<uint16_t>(~kButtons[escapeButtons[escapeContext]].mask);
            }
        }

        // keys that push a stick, in play only; opposite directions together leave the stick as it was
        for (int i = 0; i < StickCount && !menu; i += 2)
        {
            bool pushed[2] = {false, false};
            for (int side = 0; side < 2; ++side)
            {
                const Binding &b = bindings.sticks[i + side];
                if (keyboard)
                    for (int key : b.keys)
                        if (src.keyDown(key))
                            pushed[side] = used.key = true;
                if (useGamepad)
                    for (int button : b.pads)
                        if (src.padDown(button))
                            pushed[side] = used.pad = true; // MKSM 0110: a gamepad button on a stick counts as the gamepad used
            }
            if (pushed[0] != pushed[1])
            {
                const StickInfo &stick = kSticks[i + (pushed[0] ? 0 : 1)];
                data[stick.byte] = stick.value;
            }
        }

        if (keyboard && src.keyDown(kEscapeKey))
            used.key = true;
        return btns;
    }

    // MKSM 0111: the mouse camera. PS2X_MOUSE_CAMERA=0 turns it off (the mouse's buttons still press, the window never
    // takes the mouse); PS2X_MOUSE_SENSITIVITY scales the speed (1 by default, 0.1 to 10); PS2X_MOUSE_INVERT_Y=1
    // turns the camera down when the mouse goes up.
    struct MouseSettings
    {
        bool camera = true;
        float sensitivity = 1.0f;
        bool invertY = false;
    };

    inline MouseSettings mouseFromEnvironment()
    {
        MouseSettings m;
        if (const char *v = std::getenv("PS2X_MOUSE_CAMERA"))
            m.camera = std::strcmp(v, "0") != 0;
        if (const char *v = std::getenv("PS2X_MOUSE_SENSITIVITY"))
        {
            const float f = std::strtof(v, nullptr);
            if (f > 0.0f)
                m.sensitivity = std::clamp(f, 0.1f, 10.0f);
        }
        if (const char *v = std::getenv("PS2X_MOUSE_INVERT_Y"))
            m.invertY = std::strcmp(v, "1") == 0;
        return m;
    }

    // MKSM 0111: the mouse's speed (pixels a second) as a stick byte: pushed in proportion to the speed, its end at
    // kMouseFullSpeed with sensitivity 1, and lifted past the game's dead zone (kMouseLift) so that a slow move turns
    // the camera too; below kMouseStill the centre (0x80).
    inline constexpr float kMouseFullSpeed = 1200.0f;
    inline constexpr float kMouseLift = 0.2f;
    inline constexpr float kMouseStill = 10.0f;

    inline uint8_t mouseStickByte(float speed, float sensitivity)
    {
        const float scaled = speed * sensitivity;
        if (std::fabs(scaled) < kMouseStill)
            return 0x80;
        const float push = std::min(1.0f, kMouseLift + (1.0f - kMouseLift) * std::fabs(scaled) / kMouseFullSpeed);
        const float value = 128.0f + (scaled < 0.0f ? -push : push) * 127.0f;
        return static_cast<uint8_t>(std::clamp(value, 0.0f, 255.0f));
    }

    // MKSM 0111: when the window takes the mouse (hides it and reads its movement) and gives it back. F10 (toggle)
    // switches; a click in play takes it; a menu gives it back and takes it again when the menu closes, unless F10
    // gave it back; losing the focus gives it back for good (a click takes it again). Returns +1 to take, -1 to give
    // back, 0 for nothing.
    struct MouseCapture
    {
        bool captured = false;
        bool resumeAfterMenu = false;
    };

    inline int mouseCaptureStep(MouseCapture &s, bool enabled, bool focused, bool menu, bool toggle, bool click)
    {
        if (!enabled || !focused)
        {
            s.resumeAfterMenu = false;
            if (!s.captured)
                return 0;
            s.captured = false;
            return -1;
        }
        if (toggle)
        {
            s.resumeAfterMenu = false;
            if (s.captured)
            {
                s.captured = false;
                return -1;
            }
            if (menu)
                return 0;
            s.captured = true;
            return 1;
        }
        if (menu)
        {
            if (!s.captured)
                return 0;
            s.captured = false;
            s.resumeAfterMenu = true;
            return -1;
        }
        if (!s.captured && (click || s.resumeAfterMenu))
        {
            s.captured = true;
            s.resumeAfterMenu = false;
            return 1;
        }
        return 0;
    }

    // MKSM 0112: the gamepad each player's port reads. PS2X_PAD_PLAYER2: auto (unset too), pad2, pad1.
    //   pad2: player 1 has the keyboard and the first gamepad, player 2 the second;
    //   pad1: player 1 the keyboard alone, player 2 the first gamepad;
    //   auto: as pad2, but when the game enters Ko-op or Versus (PSPadBackend::setMultiplayer) with one gamepad
    //   only, that gamepad plays player 2 and player 1 the keyboard (a second gamepad connected later then joins
    //   player 1), until the game leaves the mode; decided once on entering it, so no player's gamepad changes hands.
    enum Player2 { Player2Auto, Player2SecondPad, Player2FirstPad };

    inline int player2Named(const char *value)
    {
        if (value && std::strcmp(value, "pad2") == 0)
            return Player2SecondPad;
        if (value && std::strcmp(value, "pad1") == 0)
            return Player2FirstPad;
        return Player2Auto;
    }

    struct PortPads
    {
        bool multiplayer = false;
        bool firstPadToPlayer2 = false; // auto's decision
    };

    // the gamepads of ports 0 and 1 (-1: none)
    inline void portPads(int player2, PortPads &s, bool multiplayer, bool secondPad, int &pad0, int &pad1)
    {
        if (player2 == Player2FirstPad)
        {
            pad0 = -1;
            pad1 = 0;
            return;
        }
        if (player2 == Player2Auto && multiplayer && !s.multiplayer)
            s.firstPadToPlayer2 = !secondPad;
        s.multiplayer = multiplayer;
        if (!multiplayer || player2 != Player2Auto)
            s.firstPadToPlayer2 = false;
        pad0 = s.firstPadToPlayer2 ? 1 : 0;
        pad1 = s.firstPadToPlayer2 ? 0 : 1;
    }

    // MKSM 0110: which device the prompts follow after a read: 0 none yet, 1 keyboard, 2 gamepad (PSPadBackend::
    // InputDevice). Only player 1's port (0) decides; the keyboard wins when both were used; a gamepad that went away
    // (not useGamepad) hands the prompts back to the keyboard.
    inline int deviceAfter(int current, int port, const Used &used, bool useGamepad)
    {
        if (port != 0)
            return current;
        if (used.key)
            return 1;
        if (used.pad)
            return 2;
        if (!useGamepad && current == 2)
            return 1;
        return current;
    }
}

#endif
