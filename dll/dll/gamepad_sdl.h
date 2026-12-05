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

// touchpad_as_back: the touchpad click of PS4/PS5 pads also counts as the Back button
// returns false if SDL couldn't be initialized
bool init(bool touchpad_as_back);
void shutdown();
// finds new/removed pads and reads the state of all of them
void update();

// 'slot' is 0 - 3 like GAMEPAD_DEVICE
bool is_connected(int slot);
bool button_down(int slot, int gamepad_button); // GAMEPAD_BUTTON
float trigger_length(int slot, int gamepad_trigger); // GAMEPAD_TRIGGER, 0.0 - 1.0
float stick_length(int slot, int gamepad_stick);     // GAMEPAD_STICK, 0.0 - 1.0 after the dead zone
void stick_norm_xy(int slot, int gamepad_stick, float *out_x, float *out_y);
// left: low frequency (big) motor, right: high frequency (small) motor, both 0.0 - 1.0
// rumble_length_ms == 0 means until the next call
void set_rumble(int slot, float left, float right, unsigned int rumble_length_ms);
Type get_type(int slot);

}

#endif // GBE_GAMEPAD_SDL_H
