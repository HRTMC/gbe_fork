/* Optional SDL3 gamepad backend, an alternative to the bundled 'gamepad' library (libs/gamepad).
   Enabled with 'use_sdl=1' in configs.app.ini [app::controller].

   It provides the same kind of data (buttons, triggers, sticks, rumble) with the same value ranges
   and dead zones as the bundled library, plus the controller family reported by SDL.

   This file is part of the Goldberg Emulator, GNU LGPL v3 or later. */

#ifndef GBE_GAMEPAD_SDL_H
#define GBE_GAMEPAD_SDL_H

namespace sdl_pad {

enum Type {
    TYPE_UNKNOWN = 0,
    TYPE_XBOX360,
    TYPE_XBOXONE,
    TYPE_PS3,
    TYPE_PS4,
    TYPE_PS5,
    TYPE_SWITCH,
};

// touchpad_as_back: the touchpad click of PS4/PS5 pads acts as the Back button, and
// is no longer reported as touchpad click/touch (EXTRA_TOUCHPAD_*)
// ps3_driver: which SDL driver reads a DualShock 3 on Windows, SDL has none of the DS3 drivers enabled by default there:
//   "sxs": the Sony sixaxis driver, for DsHidMini in its SXS mode (sixaxis.sys compatible), this one can rumble
//   "hid": the PS3 driver, for a DS3 that works like a real DS3 over USB
//   "" or anything else: nothing is enabled, the DS3 is read by SDL's generic Windows drivers, there is no rumble with some of the DsHidMini modes
// returns false if SDL couldn't be initialized
bool init(bool touchpad_as_back, const char *ps3_driver);
void shutdown();
// finds new/removed pads and reads the state of all of them
void update();

// buttons that the bundled gamepad library doesn't have
enum ExtraButton {
    EXTRA_TOUCHPAD_CLICK = 0,
    EXTRA_TOUCHPAD_TOUCH,
    EXTRA_MISC1,
    EXTRA_LEFT_PADDLE1,
    EXTRA_LEFT_PADDLE2,
    EXTRA_RIGHT_PADDLE1,
    EXTRA_RIGHT_PADDLE2,
};

// 'slot' is 0 - 3 like GAMEPAD_DEVICE
bool is_connected(int slot);
bool button_down(int slot, int gamepad_button); // GAMEPAD_BUTTON
bool extra_button_down(int slot, ExtraButton button);
// true if the pad has a touchpad (PS4/PS5)
bool has_touchpad(int slot);
float trigger_length(int slot, int gamepad_trigger); // GAMEPAD_TRIGGER, 0.0 - 1.0
float stick_length(int slot, int gamepad_stick);     // GAMEPAD_STICK, 0.0 - 1.0 after the dead zone
void stick_norm_xy(int slot, int gamepad_stick, float *out_x, float *out_y);
// left: low frequency (big) motor, right: high frequency (small) motor, both 0.0 - 1.0
// rumble_length_ms == 0 means until the next call
void set_rumble(int slot, float left, float right, unsigned int rumble_length_ms);
Type get_type(int slot);

}

#endif // GBE_GAMEPAD_SDL_H
