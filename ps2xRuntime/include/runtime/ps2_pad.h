#ifndef PS2_PAD_H
#define PS2_PAD_H

#include <cstddef>
#include <cstdint>

class PSPadBackend
{
public:
    PSPadBackend() = default;
    ~PSPadBackend() = default;

    bool readState(int port, int slot, uint8_t *data, size_t size);
    static void reloadBindings(); // MKSM: PS2X_PAD_<BUTTON> read again at the next read (ps2_pad_bindings.h)
    static void markMenu(); // MKSM: a menu is open: the menu bindings (PS2X_PAD_MENU_<BUTTON>) apply for the next 250 ms
};

#endif
