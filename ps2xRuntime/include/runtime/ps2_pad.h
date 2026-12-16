#ifndef PS2_PAD_H
#define PS2_PAD_H

#include <cstddef>
#include <cstdint>
#include <string>

class PSPadBackend
{
public:
    PSPadBackend() = default;
    ~PSPadBackend() = default;

    bool readState(int port, int slot, uint8_t *data, size_t size);
    static void reloadBindings(); // MKSM: PS2X_PAD_<BUTTON> read again at the next read (ps2_pad_bindings.h)
    // MKSM: the device the player used last (a key or a gamepad button or stick), for button prompts that follow it,
    // and the name of that gamepad (raylib's GetGamepadName)
    enum class InputDevice { None, Keyboard, Gamepad };
    static InputDevice lastInputDevice();
    static std::string lastGamepadName();
    static void markMenu(); // MKSM: a menu is open: the menu bindings (PS2X_PAD_MENU_<BUTTON>) apply for the next 250 ms
    // MKSM 0111: the mouse, sampled by the window's thread once a frame (after EndDrawing): takes or gives back the
    // mouse (F10, a click in play, menus, the focus), its buttons and wheel, and its speed for the right stick
    static void windowFrame();
    static bool mouseCaptured();
    // MKSM 0112: the game is in Ko-op or Versus (told by the game's override): with PS2X_PAD_PLAYER2=auto and one
    // gamepad, that gamepad plays player 2
    static void setMultiplayer(bool multiplayer);
};

#endif
