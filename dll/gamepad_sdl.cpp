/* This file is part of the Goldberg Emulator, GNU LGPL v3 or later.
   See dll/dll/gamepad_sdl.h */

#include "dll/gamepad_sdl.h"

#if defined(CONTROLLER_SUPPORT)

#include "dll/common_includes.h"

#include <SDL3/SDL.h>
#include <cmath>
#include <mutex>
#include <string>

namespace {

constexpr int SLOT_COUNT = GAMEPAD_COUNT; // 4

struct Slot {
    SDL_JoystickID id = 0;
    SDL_Gamepad *pad = nullptr;
    // the last error of SDL_RumbleGamepad, to log a failure only when it changes
    std::string rumble_error{};

    // state read in update()
    bool buttons[SDL_GAMEPAD_BUTTON_COUNT]{};
    bool touchpad_touched = false;
    float stick_x[STICK_COUNT]{}, stick_y[STICK_COUNT]{};   // after the dead zone, y up is positive
    float stick_len[STICK_COUNT]{};
    float trigger[TRIGGER_COUNT]{};
};

std::recursive_mutex mtx{};
Slot slots[SLOT_COUNT]{};
bool initialized = false;
bool touchpad_back = false;

// same dead zones and scaling as libs/gamepad/gamepad.c
void update_stick(Slot &s, int stick, Sint16 raw_x, Sint16 raw_y, float deadzone)
{
    // SDL: up is negative, XInput (what the rest of the emulator expects): up is positive
    const float x = (float)raw_x;
    const float y = (raw_y == -32768) ? 32767.0f : -(float)raw_y;

    float length = std::sqrt(x * x + y * y);
    if (length > deadzone) {
        if (length > 32767.0f) length = 32767.0f;
        s.stick_x[stick] = std::max(-1.0f, x / length);
        s.stick_y[stick] = std::max(-1.0f, y / length);
        s.stick_len[stick] = (length - deadzone) / (32767.0f - deadzone);
    } else {
        s.stick_x[stick] = s.stick_y[stick] = 0.0f;
        s.stick_len[stick] = 0.0f;
    }
}

float trigger_value(Sint16 raw)
{
    // SDL: 0 - 32767, the dead zone is defined for 0 - 255
    const float value = std::max<float>(0.0f, (float)raw) * 255.0f / 32767.0f;
    if (value > GAMEPAD_DEADZONE_TRIGGER) {
        return (value - GAMEPAD_DEADZONE_TRIGGER) / (255.0f - GAMEPAD_DEADZONE_TRIGGER);
    }
    return 0.0f;
}

void close_slot(Slot &s)
{
    if (s.pad) SDL_CloseGamepad(s.pad);
    s = Slot{};
}

// what SDL knows about a pad that was opened: which driver reads it, and if it can rumble
void log_pad_info(Slot &s)
{
    char guid[64] = {};
    SDL_GUIDToString(SDL_GetJoystickGUID(SDL_GetGamepadJoystick(s.pad)), guid, sizeof(guid));
    const char *path = SDL_GetGamepadPath(s.pad);
    const bool can_rumble = SDL_GetBooleanProperty(SDL_GetGamepadProperties(s.pad), SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
    PRINT_DEBUG("SDL gamepad id %u: vendor 0x%04X product 0x%04X, guid %s, path '%s', can rumble: %s", (unsigned)s.id,
                (unsigned)SDL_GetGamepadVendor(s.pad), (unsigned)SDL_GetGamepadProduct(s.pad), guid, path ? path : "",
                can_rumble ? "yes" : "no");

    if (!can_rumble && SDL_GetGamepadType(s.pad) == SDL_GAMEPAD_TYPE_PS3) {
        PRINT_DEBUG("SDL has no rumble for this DualShock 3: with DsHidMini in SXS mode set 'sdl_ps3_driver=sxs' in configs.app.ini [app::controller]");
    }
}

// keeps the slot of pads that stay connected, new pads take the first free slot
void refresh_devices()
{
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    if (!ids) return;

    // close removed pads
    for (auto &s : slots) {
        if (!s.pad) continue;
        bool present = SDL_GamepadConnected(s.pad);
        if (present) {
            present = false;
            for (int i = 0; i < count; ++i) {
                if (ids[i] == s.id) { present = true; break; }
            }
        }
        if (!present) {
            PRINT_DEBUG("SDL gamepad removed: id %u", (unsigned)s.id);
            close_slot(s);
        }
    }

    // open new pads
    for (int i = 0; i < count; ++i) {
        bool known = false;
        for (const auto &s : slots) {
            if (s.pad && s.id == ids[i]) { known = true; break; }
        }
        if (known) continue;

        for (auto &s : slots) {
            if (s.pad) continue;
            s.pad = SDL_OpenGamepad(ids[i]);
            if (s.pad) {
                s.id = ids[i];
                PRINT_DEBUG("SDL gamepad added: id %u '%s' type %i", (unsigned)ids[i], SDL_GetGamepadName(s.pad), (int)SDL_GetGamepadType(s.pad));
                log_pad_info(s);
            } else {
                PRINT_DEBUG("failed to open SDL gamepad %u: %s", (unsigned)ids[i], SDL_GetError());
            }
            break;
        }
    }

    SDL_free(ids);
}

void read_state(Slot &s)
{
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
        s.buttons[b] = SDL_GetGamepadButton(s.pad, (SDL_GamepadButton)b);
    }

    update_stick(s, STICK_LEFT,
                 SDL_GetGamepadAxis(s.pad, SDL_GAMEPAD_AXIS_LEFTX), SDL_GetGamepadAxis(s.pad, SDL_GAMEPAD_AXIS_LEFTY),
                 (float)GAMEPAD_DEADZONE_LEFT_STICK);
    update_stick(s, STICK_RIGHT,
                 SDL_GetGamepadAxis(s.pad, SDL_GAMEPAD_AXIS_RIGHTX), SDL_GetGamepadAxis(s.pad, SDL_GAMEPAD_AXIS_RIGHTY),
                 (float)GAMEPAD_DEADZONE_RIGHT_STICK);

    // touchpad fingers (only reported by the HIDAPI PS4/PS5 drivers)
    s.touchpad_touched = false;
    const int touchpads = SDL_GetNumGamepadTouchpads(s.pad);
    for (int t = 0; t < touchpads && !s.touchpad_touched; ++t) {
        const int fingers = SDL_GetNumGamepadTouchpadFingers(s.pad, t);
        for (int f = 0; f < fingers; ++f) {
            bool down = false;
            float x = 0, y = 0, pressure = 0;
            if (SDL_GetGamepadTouchpadFinger(s.pad, t, f, &down, &x, &y, &pressure) && down) {
                s.touchpad_touched = true;
                break;
            }
        }
    }

    s.trigger[TRIGGER_LEFT] = trigger_value(SDL_GetGamepadAxis(s.pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
    s.trigger[TRIGGER_RIGHT] = trigger_value(SDL_GetGamepadAxis(s.pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
}

bool valid(int slot)
{
    return slot >= 0 && slot < SLOT_COUNT && slots[slot].pad != nullptr;
}

}

namespace sdl_pad {

bool init(bool touchpad_as_back, const char *ps3_driver)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (initialized) return true;

    touchpad_back = touchpad_as_back;

    // there is no window, so pads must report in the background
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    // The DualShock 3 drivers of SDL are disabled by default on Windows. DsHidMini in its SXS mode talks like the
    // official Sony driver (sixaxis.sys), the DS3 is read with the feature report 0 and rumbles with a command packet.
    // The hints must be set before SDL is initialized, an environment variable with the same name has priority over them.
    const std::string driver = ps3_driver ? ps3_driver : "";
    if (driver == "sxs") {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3_SIXAXIS_DRIVER, "1");
    } else if (driver == "hid") {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3, "1");
    }
    PRINT_DEBUG("SDL DualShock 3 driver: '%s'", driver.c_str());

    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        PRINT_DEBUG("SDL_InitSubSystem(SDL_INIT_GAMEPAD) failed: %s", SDL_GetError());
        return false;
    }

    // nothing reads the SDL event queue, the state is polled
    SDL_SetJoystickEventsEnabled(false);
    SDL_SetGamepadEventsEnabled(false);

    initialized = true;
    PRINT_DEBUG("SDL gamepad backend initialized");
    update();
    return true;
}

void shutdown()
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (!initialized) return;

    for (auto &s : slots) close_slot(s);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    initialized = false;
}

void update()
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (!initialized) return;

    SDL_UpdateGamepads();
    refresh_devices();
    for (auto &s : slots) {
        if (s.pad) read_state(s);
    }
}

bool is_connected(int slot)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    return valid(slot);
}

bool button_down(int slot, int gamepad_button)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (!valid(slot)) return false;

    const auto &b = slots[slot].buttons;
    switch (gamepad_button) {
        case BUTTON_DPAD_UP:        return b[SDL_GAMEPAD_BUTTON_DPAD_UP];
        case BUTTON_DPAD_DOWN:      return b[SDL_GAMEPAD_BUTTON_DPAD_DOWN];
        case BUTTON_DPAD_LEFT:      return b[SDL_GAMEPAD_BUTTON_DPAD_LEFT];
        case BUTTON_DPAD_RIGHT:     return b[SDL_GAMEPAD_BUTTON_DPAD_RIGHT];
        case BUTTON_START:          return b[SDL_GAMEPAD_BUTTON_START];
        case BUTTON_BACK:           return b[SDL_GAMEPAD_BUTTON_BACK] || (touchpad_back && b[SDL_GAMEPAD_BUTTON_TOUCHPAD]);
        case BUTTON_LEFT_THUMB:     return b[SDL_GAMEPAD_BUTTON_LEFT_STICK];
        case BUTTON_RIGHT_THUMB:    return b[SDL_GAMEPAD_BUTTON_RIGHT_STICK];
        case BUTTON_LEFT_SHOULDER:  return b[SDL_GAMEPAD_BUTTON_LEFT_SHOULDER];
        case BUTTON_RIGHT_SHOULDER: return b[SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER];
        // by position, the same as an XInput pad
        case BUTTON_A:              return b[SDL_GAMEPAD_BUTTON_SOUTH];
        case BUTTON_B:              return b[SDL_GAMEPAD_BUTTON_EAST];
        case BUTTON_X:              return b[SDL_GAMEPAD_BUTTON_WEST];
        case BUTTON_Y:              return b[SDL_GAMEPAD_BUTTON_NORTH];
        default:                    return false;
    }
}

bool has_touchpad(int slot)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (!valid(slot)) return false;
    // the button exists in the mapping (DirectInput/RawInput), or the driver reports touchpad fingers (HIDAPI)
    return SDL_GamepadHasButton(slots[slot].pad, SDL_GAMEPAD_BUTTON_TOUCHPAD) || SDL_GetNumGamepadTouchpads(slots[slot].pad) > 0;
}

bool extra_button_down(int slot, ExtraButton button)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (!valid(slot)) return false;

    const auto &s = slots[slot];
    switch (button) {
        // with touchpad_as_back the touchpad only acts as the Back button
        case EXTRA_TOUCHPAD_CLICK: return !touchpad_back && s.buttons[SDL_GAMEPAD_BUTTON_TOUCHPAD];
        case EXTRA_TOUCHPAD_TOUCH: return !touchpad_back && s.touchpad_touched;
        case EXTRA_MISC1:          return s.buttons[SDL_GAMEPAD_BUTTON_MISC1];
        case EXTRA_LEFT_PADDLE1:   return s.buttons[SDL_GAMEPAD_BUTTON_LEFT_PADDLE1];
        case EXTRA_LEFT_PADDLE2:   return s.buttons[SDL_GAMEPAD_BUTTON_LEFT_PADDLE2];
        case EXTRA_RIGHT_PADDLE1:  return s.buttons[SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1];
        case EXTRA_RIGHT_PADDLE2:  return s.buttons[SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2];
        default:                   return false;
    }
}

float trigger_length(int slot, int gamepad_trigger)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (!valid(slot) || gamepad_trigger < 0 || gamepad_trigger >= TRIGGER_COUNT) return 0.0f;
    return slots[slot].trigger[gamepad_trigger];
}

float stick_length(int slot, int gamepad_stick)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (!valid(slot) || gamepad_stick < 0 || gamepad_stick >= STICK_COUNT) return 0.0f;
    return slots[slot].stick_len[gamepad_stick];
}

void stick_norm_xy(int slot, int gamepad_stick, float *out_x, float *out_y)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    *out_x = *out_y = 0.0f;
    if (!valid(slot) || gamepad_stick < 0 || gamepad_stick >= STICK_COUNT) return;
    *out_x = slots[slot].stick_x[gamepad_stick];
    *out_y = slots[slot].stick_y[gamepad_stick];
}

void set_rumble(int slot, float left, float right, unsigned int rumble_length_ms)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (!valid(slot)) return;

    const Uint16 low = (Uint16)(std::min(1.0f, std::max(0.0f, left)) * 65535.0f);
    const Uint16 high = (Uint16)(std::min(1.0f, std::max(0.0f, right)) * 65535.0f);
    // a duration of 0 would stop the rumble right away in SDL, but it has to last until the next call like XInput
    const Uint32 duration = rumble_length_ms ? rumble_length_ms : 0xFFFFFFFFu;
    Slot &s = slots[slot];
    if (SDL_RumbleGamepad(s.pad, low, high, duration)) {
        s.rumble_error.clear();
    } else {
        // the game sets the rumble many times a second, so only log when the error changes
        const std::string error = SDL_GetError();
        if (error != s.rumble_error) {
            s.rumble_error = error;
            PRINT_DEBUG("SDL_RumbleGamepad failed for slot %i: %s", slot, error.c_str());
        }
    }
}

Type get_type(int slot)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (!valid(slot)) return TYPE_UNKNOWN;

    switch (SDL_GetGamepadType(slots[slot].pad)) {
        case SDL_GAMEPAD_TYPE_XBOX360:                          return TYPE_XBOX360;
        case SDL_GAMEPAD_TYPE_XBOXONE:                          return TYPE_XBOXONE;
        case SDL_GAMEPAD_TYPE_PS3:                              return TYPE_PS3;
        case SDL_GAMEPAD_TYPE_PS4:                              return TYPE_PS4;
        case SDL_GAMEPAD_TYPE_PS5:                              return TYPE_PS5;
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:      return TYPE_SWITCH;
        default:                                                return TYPE_UNKNOWN;
    }
}

}

#else // !CONTROLLER_SUPPORT

namespace sdl_pad {

bool init(bool, const char *) { return false; }
void shutdown() {}
void update() {}
bool is_connected(int) { return false; }
bool button_down(int, int) { return false; }
bool extra_button_down(int, ExtraButton) { return false; }
bool has_touchpad(int) { return false; }
float trigger_length(int, int) { return 0.0f; }
float stick_length(int, int) { return 0.0f; }
void stick_norm_xy(int, int, float *out_x, float *out_y) { *out_x = *out_y = 0.0f; }
void set_rumble(int, float, float, unsigned int) {}
Type get_type(int) { return TYPE_UNKNOWN; }

}

#endif
