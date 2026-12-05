/* This file is part of the Goldberg Emulator, GNU LGPL v3 or later.
   See dll/dll/gamepad_sdl.h */

#include "dll/gamepad_sdl.h"

#if defined(CONTROLLER_SUPPORT)

#include "dll/common_includes.h"

#include <SDL3/SDL.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>

namespace {

constexpr int SLOT_COUNT = GAMEPAD_COUNT; // 4

struct Slot {
    SDL_JoystickID id = 0;
    SDL_Gamepad *pad = nullptr;

    // state read in update()
    bool buttons[SDL_GAMEPAD_BUTTON_COUNT]{};
    bool touchpad_touched = false;
    float stick_x[STICK_COUNT]{}, stick_y[STICK_COUNT]{};   // after the dead zone, y up is positive
    float stick_len[STICK_COUNT]{};
    float trigger[TRIGGER_COUNT]{};

    // last rumble that was asked for, 0.0 - 1.0
    float rumble_left = 0.0f;
    float rumble_right = 0.0f;
    // the light motor of a DS3 is currently switched on by the PWM
    bool light_motor_on = false;
};

std::recursive_mutex mtx{};
Slot slots[SLOT_COUNT]{};
bool initialized = false;
bool touchpad_back = false;
bool smooth_light = false;

// PWM of the light motor of the DualShock 3: 10 steps of 5 ms
constexpr int PWM_TICK_MS = 5;
constexpr int PWM_STEPS = 10;
std::thread pwm_thread{};
std::atomic<bool> pwm_running{false};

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

Uint16 to_u16(float value)
{
    return (Uint16)(std::min(1.0f, std::max(0.0f, value)) * 65535.0f);
}

bool is_ps3(const Slot &s)
{
    return s.pad && SDL_GetGamepadType(s.pad) == SDL_GAMEPAD_TYPE_PS3;
}

// the light motor of a DS3 can't be dimmed, a value in between is done with PWM
bool needs_pwm(const Slot &s)
{
    return smooth_light && is_ps3(s) && s.rumble_right > 0.0f && s.rumble_right < 1.0f;
}

void apply_rumble(Slot &s, bool light_motor_on)
{
    // a duration of 0 would stop the rumble right away in SDL, but it has to last until the next call like XInput
    const Uint32 duration = 0xFFFFFFFFu;
    const float right = needs_pwm(s) ? (light_motor_on ? 1.0f : 0.0f) : s.rumble_right;
    s.light_motor_on = light_motor_on;
    SDL_RumbleGamepad(s.pad, to_u16(s.rumble_left), to_u16(right), duration);
}

void pwm_loop()
{
    int tick = 0;
    while (pwm_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(PWM_TICK_MS));
        tick = (tick + 1) % PWM_STEPS;

        std::lock_guard<std::recursive_mutex> lock(mtx);
        for (auto &s : slots) {
            if (!needs_pwm(s)) continue;

            // on for the first 'on_steps' ticks of every period, at least 1 and at most PWM_STEPS - 1
            const int on_steps = std::min(PWM_STEPS - 1, std::max(1, (int)std::lround(s.rumble_right * PWM_STEPS)));
            const bool on = tick < on_steps;
            if (on != s.light_motor_on) apply_rumble(s, on);
        }
    }
}

bool valid(int slot)
{
    return slot >= 0 && slot < SLOT_COUNT && slots[slot].pad != nullptr;
}

}

namespace sdl_pad {

bool init(bool touchpad_as_back, bool smooth_light_motor)
{
    std::lock_guard<std::recursive_mutex> lock(mtx);
    if (initialized) return true;

    touchpad_back = touchpad_as_back;
    smooth_light = smooth_light_motor;

    // there is no window, so pads must report in the background
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        PRINT_DEBUG("SDL_InitSubSystem(SDL_INIT_GAMEPAD) failed: %s", SDL_GetError());
        return false;
    }

    // nothing reads the SDL event queue, the state is polled
    SDL_SetJoystickEventsEnabled(false);
    SDL_SetGamepadEventsEnabled(false);

    initialized = true;
    if (smooth_light) {
        pwm_running = true;
        pwm_thread = std::thread(pwm_loop);
    }
    PRINT_DEBUG("SDL gamepad backend initialized");
    update();
    return true;
}

void shutdown()
{
    // the PWM thread takes the same mutex, so it must be stopped without holding it
    pwm_running = false;
    if (pwm_thread.joinable()) pwm_thread.join();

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

    Slot &s = slots[slot];
    s.rumble_left = std::min(1.0f, std::max(0.0f, left));
    s.rumble_right = std::min(1.0f, std::max(0.0f, right));

    if (needs_pwm(s)) {
        // starts with the motor on, the PWM thread switches it off and on again
        apply_rumble(s, true);
        return;
    }

    // a duration of 0 would stop the rumble right away in SDL, but it has to last until the next call like XInput
    const Uint32 duration = rumble_length_ms ? rumble_length_ms : 0xFFFFFFFFu;
    s.light_motor_on = false;
    SDL_RumbleGamepad(s.pad, to_u16(s.rumble_left), to_u16(s.rumble_right), duration);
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

bool init(bool, bool) { return false; }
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
