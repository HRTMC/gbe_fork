/* Copyright (C) 2019 Mr Goldberg
   This file is part of the Goldberg Emulator

   The Goldberg Emulator is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public
   License as published by the Free Software Foundation; either
   version 3 of the License, or (at your option) any later version.

   The Goldberg Emulator is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the Goldberg Emulator; if not, see
   <http://www.gnu.org/licenses/>.  */

#include "dll/steam_controller.h"
#include "dll/gamepad_sdl.h"
#include "dll/dll.h"
#include "dll/steam_client.h"

#define JOY_ID_START 10
#define STICK_DPAD 3
#define DEADZONE_BUTTON_STICK 0.3



#if !defined(CONTROLLER_SUPPORT)

inline void GamepadInit(void) {}
inline void GamepadShutdown(void) {}
inline void GamepadUpdate(void) {}
inline GAMEPAD_BOOL GamepadIsConnected(GAMEPAD_DEVICE device) { return GAMEPAD_FALSE; }
inline GAMEPAD_BOOL GamepadButtonDown(GAMEPAD_DEVICE device, GAMEPAD_BUTTON button) { return GAMEPAD_FALSE; }
inline float GamepadTriggerLength(GAMEPAD_DEVICE device, GAMEPAD_TRIGGER trigger) { return 0.0; }
inline GAMEPAD_STICKDIR GamepadStickDir(GAMEPAD_DEVICE device, GAMEPAD_STICK stick) { return STICKDIR_CENTER; }
inline void GamepadStickNormXY(GAMEPAD_DEVICE device, GAMEPAD_STICK stick, float* outX, float* outY) {}
inline float GamepadStickLength(GAMEPAD_DEVICE device, GAMEPAD_STICK stick) { return 0.0; }
inline void GamepadSetRumble(GAMEPAD_DEVICE device, float left, float right,  unsigned int rumble_length_ms) {}

#endif


// ---- gamepad backend: the bundled gamepad library (XInput on Windows), or SDL3 with 'use_sdl=1' in configs.app.ini ----
static bool gbe_use_sdl = false;
static unsigned int gbe_rumble_strength = 100;
static bool gbe_rumble_swap_motors = false;

// left: heavy motor, right: light motor, both 0.0 - 1.0
static void gbe_rumble_adjust(float &left, float &right, unsigned int strength_percent, bool swap_motors)
{
    if (swap_motors) std::swap(left, right);
    const float scale = (float)std::min(100u, strength_percent) / 100.0f;
    left = std::min(1.0f, std::max(0.0f, left * scale));
    right = std::min(1.0f, std::max(0.0f, right * scale));
}

static void gbe_pad_select_backend(bool use_sdl, bool touchpad_as_back, const std::string &sdl_ps3_driver)
{
    gbe_use_sdl = use_sdl && sdl_pad::init(touchpad_as_back, sdl_ps3_driver.c_str());
    if (use_sdl && !gbe_use_sdl) {
        PRINT_DEBUG("SDL gamepad backend failed to start, using the default one");
    }
}

static void gbe_pad_init() { if (!gbe_use_sdl) GamepadInit(); }
static void gbe_pad_shutdown()
{
    if (gbe_use_sdl) {
        sdl_pad::shutdown();
        gbe_use_sdl = false;
    } else {
        GamepadShutdown();
    }
}
static void gbe_pad_update() { if (gbe_use_sdl) sdl_pad::update(); else GamepadUpdate(); }
static GAMEPAD_BOOL gbe_pad_is_connected(GAMEPAD_DEVICE device)
{
    return gbe_use_sdl ? (sdl_pad::is_connected((int)device) ? GAMEPAD_TRUE : GAMEPAD_FALSE) : GamepadIsConnected(device);
}
static GAMEPAD_BOOL gbe_pad_button_down(GAMEPAD_DEVICE device, GAMEPAD_BUTTON button)
{
    return gbe_use_sdl ? (sdl_pad::button_down((int)device, (int)button) ? GAMEPAD_TRUE : GAMEPAD_FALSE) : GamepadButtonDown(device, button);
}
static float gbe_pad_trigger_length(GAMEPAD_DEVICE device, GAMEPAD_TRIGGER trigger)
{
    return gbe_use_sdl ? sdl_pad::trigger_length((int)device, (int)trigger) : GamepadTriggerLength(device, trigger);
}
static float gbe_pad_stick_length(GAMEPAD_DEVICE device, GAMEPAD_STICK stick)
{
    return gbe_use_sdl ? sdl_pad::stick_length((int)device, (int)stick) : GamepadStickLength(device, stick);
}
static void gbe_pad_stick_norm_xy(GAMEPAD_DEVICE device, GAMEPAD_STICK stick, float *out_x, float *out_y)
{
    if (gbe_use_sdl) sdl_pad::stick_norm_xy((int)device, (int)stick, out_x, out_y);
    else GamepadStickNormXY(device, stick, out_x, out_y);
}
static void gbe_pad_set_rumble(GAMEPAD_DEVICE device, float left, float right, unsigned int rumble_length_ms)
{
    gbe_rumble_adjust(left, right, gbe_rumble_strength, gbe_rumble_swap_motors);
    if (gbe_use_sdl) sdl_pad::set_rumble((int)device, left, right, rumble_length_ms);
    else GamepadSetRumble(device, left, right, rumble_length_ms);
}

// everything below goes through the selected backend
#define GamepadInit gbe_pad_init
#define GamepadShutdown gbe_pad_shutdown
#define GamepadUpdate gbe_pad_update
#define GamepadIsConnected gbe_pad_is_connected
#define GamepadButtonDown gbe_pad_button_down
#define GamepadTriggerLength gbe_pad_trigger_length
#define GamepadStickLength gbe_pad_stick_length
#define GamepadStickNormXY gbe_pad_stick_norm_xy
#define GamepadSetRumble gbe_pad_set_rumble

// debug logs: the name of an action/action set from its handle
template <typename T>
static std::string gbe_name_of_handle(const std::map<std::string, T> &handles, uint64 handle)
{
    for (const auto &h : handles) {
        if ((uint64)h.second == handle) return h.first;
    }
    return "?";
}



Controller_Action::Controller_Action(ControllerHandle_t controller_handle) {
    this->controller_handle = controller_handle;
}

// ---- action set layers ----
// A layer is put on top of the active action set. For every physical input that the layer binds, the layer's
// binding replaces what the lower action sets have for that input, all other inputs keep their bindings.
// Activating a different action set removes all layers, activating the same one again keeps them.

static bool gbe_is_dpad_button(int button)
{
    return button == BUTTON_DPAD_UP || button == BUTTON_DPAD_DOWN || button == BUTTON_DPAD_LEFT || button == BUTTON_DPAD_RIGHT;
}

static bool gbe_is_left_stick_button(int button)
{
    return button == BUTTON_STICK_LEFT_UP || button == BUTTON_STICK_LEFT_DOWN || button == BUTTON_STICK_LEFT_LEFT || button == BUTTON_STICK_LEFT_RIGHT;
}

static bool gbe_is_right_stick_button(int button)
{
    return button == BUTTON_STICK_RIGHT_UP || button == BUTTON_STICK_RIGHT_DOWN || button == BUTTON_STICK_RIGHT_LEFT || button == BUTTON_STICK_RIGHT_RIGHT;
}

// the digital bindings and analog bindings of one layer, to see which inputs it takes over
struct Layer_Inputs {
    std::set<int> buttons{};
    std::set<int> analogs{};

    explicit Layer_Inputs(const Controller_Map &layer)
    {
        for (const auto &a : layer.active_digital) buttons.insert(a.second.begin(), a.second.end());
        for (const auto &a : layer.active_analog) analogs.insert(a.second.first.begin(), a.second.first.end());
    }

    bool any_button(bool (*is_in_group)(int)) const
    {
        for (int b : buttons) if (is_in_group(b)) return true;
        return false;
    }

    // does the layer take over this digital button? (also when it binds the whole trigger/stick/dpad as analog)
    bool overrides_button(int button) const
    {
        if (buttons.count(button)) return true;
        if (button == BUTTON_LTRIGGER) return analogs.count(TRIGGER_LEFT) > 0;
        if (button == BUTTON_RTRIGGER) return analogs.count(TRIGGER_RIGHT) > 0;
        if (gbe_is_left_stick_button(button)) return analogs.count(STICK_LEFT + JOY_ID_START) > 0;
        if (gbe_is_right_stick_button(button)) return analogs.count(STICK_RIGHT + JOY_ID_START) > 0;
        if (gbe_is_dpad_button(button)) return analogs.count(STICK_DPAD + JOY_ID_START) > 0;
        return false;
    }

    // does the layer take over this analog input? (also when it binds the buttons of the trigger/stick/dpad)
    bool overrides_analog(int analog) const
    {
        if (analogs.count(analog)) return true;
        if (analog == TRIGGER_LEFT) return buttons.count(BUTTON_LTRIGGER) > 0;
        if (analog == TRIGGER_RIGHT) return buttons.count(BUTTON_RTRIGGER) > 0;
        if (analog == STICK_LEFT + JOY_ID_START) return any_button(gbe_is_left_stick_button);
        if (analog == STICK_RIGHT + JOY_ID_START) return any_button(gbe_is_right_stick_button);
        if (analog == STICK_DPAD + JOY_ID_START) return any_button(gbe_is_dpad_button);
        return false;
    }
};

void Controller_Action::activate_action_set(ControllerDigitalActionHandle_t active_set, std::map<ControllerActionSetHandle_t, struct Controller_Map> &controller_maps) {
    auto map = controller_maps.find(active_set);
    if (map == controller_maps.end()) return;

    // a new action set removes the layers of the old one, the same one again doesn't
    if (this->active_set != active_set) active_layers.clear();

    this->active_set = active_set;
    this->active_map = map->second;
}

bool Controller_Action::activate_layer(ControllerActionSetHandle_t layer, std::map<ControllerActionSetHandle_t, struct Controller_Map> &controller_maps) {
    auto map = controller_maps.find(layer);
    if (map == controller_maps.end()) return false;

    for (const auto &l : active_layers) {
        if (l.first == layer) return false;
    }

    // at most STEAM_CONTROLLER_MAX_ACTIVE_LAYERS, the oldest one is dropped
    if (active_layers.size() >= STEAM_CONTROLLER_MAX_ACTIVE_LAYERS) active_layers.erase(active_layers.begin());

    active_layers.emplace_back(layer, map->second);
    return true;
}

bool Controller_Action::deactivate_layer(ControllerActionSetHandle_t layer) {
    for (auto l = active_layers.begin(); l != active_layers.end(); ++l) {
        if (l->first == layer) {
            active_layers.erase(l);
            return true;
        }
    }

    return false;
}

void Controller_Action::deactivate_all_layers() {
    active_layers.clear();
}

std::set<int> Controller_Action::button_id(ControllerDigitalActionHandle_t handle) {
    std::set<int> buttons{};
    auto a = active_map.active_digital.find(handle);
    if (a != active_map.active_digital.end()) buttons = a->second;

    // bottom to top
    for (const auto &layer : active_layers) {
        const Layer_Inputs inputs(layer.second);
        for (auto b = buttons.begin(); b != buttons.end(); ) {
            if (inputs.overrides_button(*b)) b = buttons.erase(b); else ++b;
        }

        auto l = layer.second.active_digital.find(handle);
        if (l != layer.second.active_digital.end()) buttons.insert(l->second.begin(), l->second.end());
    }

    return buttons;
}

std::pair<std::set<int>, enum EInputSourceMode> Controller_Action::analog_id(ControllerAnalogActionHandle_t handle) {
    std::pair<std::set<int>, enum EInputSourceMode> analog({}, k_EInputSourceMode_None);
    auto a = active_map.active_analog.find(handle);
    if (a != active_map.active_analog.end()) analog = a->second;

    for (const auto &layer : active_layers) {
        const Layer_Inputs inputs(layer.second);
        for (auto s = analog.first.begin(); s != analog.first.end(); ) {
            if (inputs.overrides_analog(*s)) s = analog.first.erase(s); else ++s;
        }

        auto l = layer.second.active_analog.find(handle);
        if (l != layer.second.active_analog.end()) {
            analog.first.insert(l->second.first.begin(), l->second.first.end());
            analog.second = l->second.second;
        }
    }

    if (analog.first.empty()) analog.second = k_EInputSourceMode_None;
    return analog;
}

bool Controller_Action::binds_digital(int button) {
    for (const auto &a : active_map.active_digital) {
        if (a.second.count(button)) return true;
    }

    for (const auto &layer : active_layers) {
        for (const auto &a : layer.second.active_digital) {
            if (a.second.count(button)) return true;
        }
    }

    return false;
}



const std::map<std::string, int> Steam_Controller::button_strings = {
    {"DUP", BUTTON_DPAD_UP},
    {"DDOWN", BUTTON_DPAD_DOWN},
    {"DLEFT", BUTTON_DPAD_LEFT},
    {"DRIGHT", BUTTON_DPAD_RIGHT},
    {"START", BUTTON_START},
    {"BACK", BUTTON_BACK},
    {"LSTICK", BUTTON_LEFT_THUMB},
    {"RSTICK", BUTTON_RIGHT_THUMB},
    {"LBUMPER", BUTTON_LEFT_SHOULDER},
    {"RBUMPER", BUTTON_RIGHT_SHOULDER},
    {"A", BUTTON_A},
    {"B", BUTTON_B},
    {"X", BUTTON_X},
    {"Y", BUTTON_Y},
    {"CLICK", BUTTON_TOUCHPAD_CLICK},
    {"TOUCH", BUTTON_TOUCHPAD_TOUCH},
    {"MISC1", BUTTON_MISC1},
    {"LPADDLE1", BUTTON_LPADDLE1},
    {"LPADDLE2", BUTTON_LPADDLE2},
    {"RPADDLE1", BUTTON_RPADDLE1},
    {"RPADDLE2", BUTTON_RPADDLE2},
    {"DLTRIGGER", BUTTON_LTRIGGER},
    {"DRTRIGGER", BUTTON_RTRIGGER},
    {"DLJOYUP", BUTTON_STICK_LEFT_UP},
    {"DLJOYDOWN", BUTTON_STICK_LEFT_DOWN},
    {"DLJOYLEFT", BUTTON_STICK_LEFT_LEFT},
    {"DLJOYRIGHT", BUTTON_STICK_LEFT_RIGHT},
    {"DRJOYUP", BUTTON_STICK_RIGHT_UP},
    {"DRJOYDOWN", BUTTON_STICK_RIGHT_DOWN},
    {"DRJOYLEFT", BUTTON_STICK_RIGHT_LEFT},
    {"DRJOYRIGHT", BUTTON_STICK_RIGHT_RIGHT},
};

const std::map<std::string, int> Steam_Controller::analog_strings = {
    {"LTRIGGER", TRIGGER_LEFT},
    {"RTRIGGER", TRIGGER_RIGHT},
    {"LJOY", STICK_LEFT + JOY_ID_START},
    {"RJOY", STICK_RIGHT + JOY_ID_START},
    {"DPAD", STICK_DPAD + JOY_ID_START},
};

const std::map<std::string, enum EInputSourceMode> Steam_Controller::analog_input_modes = {
    {"joystick_move", k_EInputSourceMode_JoystickMove},
    {"joystick_camera", k_EInputSourceMode_JoystickCamera},
    {"trigger", k_EInputSourceMode_Trigger},
};


void Steam_Controller::set_handles(std::map<std::string, std::map<std::string, std::pair<std::set<std::string>, std::string>>> action_sets)
{
    uint64 handle_num = 1;
    for (auto & set : action_sets) {
        ControllerActionSetHandle_t action_handle_num = handle_num;
        ++handle_num;

        action_handles[set.first] = action_handle_num;
        for (auto & config_key : set.second) {
            uint64 current_handle_num = handle_num;
            ++handle_num;

            for (auto & button_string : config_key.second.first) {
                auto digital = button_strings.find(button_string);
                if (digital != button_strings.end()) {
                    ControllerDigitalActionHandle_t digital_handle_num = current_handle_num;

                    if (digital_action_handles.find(config_key.first) == digital_action_handles.end()) {
                        digital_action_handles[config_key.first] = digital_handle_num;
                    } else {
                        digital_handle_num = digital_action_handles[config_key.first];
                    }

                    controller_maps[action_handle_num].active_digital[digital_handle_num].insert(digital->second);
                } else {
                    auto analog = analog_strings.find(button_string);
                    if (analog != analog_strings.end()) {
                        ControllerAnalogActionHandle_t analog_handle_num = current_handle_num;

                        enum EInputSourceMode source_mode;
                        if (analog->second == TRIGGER_LEFT || analog->second == TRIGGER_RIGHT) {
                            source_mode = k_EInputSourceMode_Trigger;
                        } else {
                            source_mode = k_EInputSourceMode_JoystickMove;
                        }

                        auto input_mode = analog_input_modes.find(config_key.second.second);
                        if (input_mode != analog_input_modes.end()) {
                            source_mode = input_mode->second;
                        }

                        if (analog_action_handles.find(config_key.first) == analog_action_handles.end()) {
                            analog_action_handles[config_key.first] = analog_handle_num;
                        } else {
                            analog_handle_num = analog_action_handles[config_key.first];
                        }

                        controller_maps[action_handle_num].active_analog[analog_handle_num].first.insert(analog->second);
                        controller_maps[action_handle_num].active_analog[analog_handle_num].second = source_mode;

                    } else {
                        PRINT_DEBUG("Did not recognize controller button %s", button_string.c_str());
                        continue;
                    }
                }
            }
        }
    }
}


void Steam_Controller::background_rumble(Rumble_Thread_Data *data)
{
    while (true) {
        unsigned short left, right;
        unsigned int rumble_length_ms;
        int gamepad = -1;
        while (gamepad == -1) {
            std::unique_lock<std::mutex> lck(data->rumble_mutex);
            if (data->kill_rumble_thread) {
                return;
            }

            data->rumble_thread_cv.wait_for(lck, std::chrono::milliseconds(1000));
            if (data->kill_rumble_thread) {
                return;
            }

            for (int i = 0; i < GAMEPAD_COUNT; ++i) {
                if (data->data[i].new_data) {
                    left = data->data[i].left;
                    right = data->data[i].right;
                    rumble_length_ms = data->data[i].rumble_length_ms;
                    data->data[i].new_data = false;
                    if (data->data[i].last_left != left || data->data[i].last_right != right) {
                        gamepad = i;
                        data->data[i].last_left = left;
                        data->data[i].last_right = right;
                        break;
                    }
                }
            }
        }

        GamepadSetRumble((GAMEPAD_DEVICE)gamepad, ((float)left) / 65535.0f, ((float)right) / 65535.0f, rumble_length_ms);
    }
}

void Steam_Controller::steam_run_every_runcb(void *object)
{
    // PRINT_DEBUG_ENTRY();

    Steam_Controller *steam_controller = (Steam_Controller *)object;
    steam_controller->RunCallbacks();
}

Steam_Controller::Steam_Controller(class Settings *settings, class SteamCallResults *callback_results, class SteamCallBacks *callbacks, class RunEveryRunCB *run_every_runcb)
{
    this->settings = settings;
    this->callback_results = callback_results;
    this->callbacks = callbacks;
    this->run_every_runcb = run_every_runcb;

    set_handles(settings->controller_settings.action_sets);
    disabled = !settings->controller_settings.enabled && action_handles.empty();
    initialized = false;
    
    this->run_every_runcb->add(&Steam_Controller::steam_run_every_runcb, this);
}

Steam_Controller::~Steam_Controller()
{
    //TODO rm network callbacks
    //TODO rumble thread
    Shutdown();
    this->run_every_runcb->remove(&Steam_Controller::steam_run_every_runcb, this);
}

// Init and Shutdown must be called when starting/ending use of this interface
bool Steam_Controller::Init(bool bExplicitlyCallRunFrame)
{
    PRINT_DEBUG("%u", bExplicitlyCallRunFrame);
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (disabled || initialized) {
        return true;
    }

    gbe_rumble_strength = settings->controller_settings.rumble_strength;
    gbe_rumble_swap_motors = settings->controller_settings.rumble_swap_motors;
    gbe_pad_select_backend(settings->controller_settings.use_sdl, settings->controller_settings.sdl_touchpad_as_back, settings->controller_settings.sdl_ps3_driver);
    GamepadInit();
    GamepadUpdate();

    for (int i = 1; i < 5; ++i) {
        struct Controller_Action cont_action(i);
        //Activate the first action set.
        //TODO: check exactly what decides which gets activated by default
        if (action_handles.size() >= 1) {
            cont_action.activate_action_set(action_handles.begin()->second, controller_maps);
        }

        controllers.insert(std::pair<ControllerHandle_t, struct Controller_Action>(i, cont_action));
    }

    rumble_thread_data = new Rumble_Thread_Data();
    background_rumble_thread = std::thread(background_rumble, rumble_thread_data);

    initialized = true;
    explicitly_call_run_frame = bExplicitlyCallRunFrame;
    return true;
}

bool Steam_Controller::Init( const char *pchAbsolutePathToControllerConfigVDF )
{
    PRINT_DEBUG("old");
    return Init();
}

bool Steam_Controller::Init()
{
    PRINT_DEBUG("(void)");
    return Init(false);
}

bool Steam_Controller::Shutdown()
{
    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (disabled || !initialized) {
        return true;
    }

    controllers = std::map<ControllerHandle_t, struct Controller_Action>();
    rumble_thread_data->rumble_mutex.lock();
    rumble_thread_data->kill_rumble_thread = true;
    rumble_thread_data->rumble_mutex.unlock();
    rumble_thread_data->rumble_thread_cv.notify_one();
    background_rumble_thread.join();
    delete rumble_thread_data;
    rumble_thread_data = nullptr;
    GamepadShutdown();
    initialized = false;
    reported_devices = 0;
    reported_configs = 0;
    return true;
}

void Steam_Controller::SetOverrideMode( const char *pchMode )
{
    PRINT_DEBUG_TODO();
}

// Set the absolute path to the Input Action Manifest file containing the in-game actions
// and file paths to the official configurations. Used in games that bundle Steam Input
// configurations inside of the game depot instead of using the Steam Workshop
bool Steam_Controller::SetInputActionManifestFilePath( const char *pchInputActionManifestAbsolutePath )
{
    PRINT_DEBUG("%s", pchInputActionManifestAbsolutePath ? pchInputActionManifestAbsolutePath : "(null)");
    // The actions come from steam_settings/controller, not from this file. Report it as accepted when those actions are
    // there: some games stop setting up Steam Input when this fails.
    return pchInputActionManifestAbsolutePath && !disabled && !action_handles.empty();
}

bool Steam_Controller::BWaitForData( bool bWaitForever, uint32 unTimeout )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return false;
}

// Returns true if new data has been received since the last time action data was accessed
// via GetDigitalActionData or GetAnalogActionData. The game will still need to call
// SteamInput()->RunFrame() or SteamAPI_RunCallbacks() before this to update the data stream
bool Steam_Controller::BNewDataAvailable()
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return false;
}

// Enable SteamInputDeviceConnected_t and SteamInputDeviceDisconnected_t callbacks.
// Each controller that is already connected will generate a device connected
// callback when you enable them
void Steam_Controller::EnableDeviceCallbacks()
{
    PRINT_DEBUG_ENTRY();
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (disabled) {
        return;
    }

    device_callbacks = true;
    report_device_changes();
}

// Posts SteamInputDeviceConnected_t (once EnableDeviceCallbacks() was called) for each gamepad that connected since the
// game last heard about it and SteamInputDeviceDisconnected_t for each one that went away, and
// SteamInputConfigurationLoaded_t once for each connected gamepad, as Steam does.
// Some games (No Man's Sky) only use a controller after its connected callback.
void Steam_Controller::report_device_changes()
{
    if (disabled || !initialized) {
        return;
    }

    for (int i = GAMEPAD_0; i <= GAMEPAD_3; ++i) {
        const unsigned int bit = 1u << i;
        const bool connected = GamepadIsConnected((GAMEPAD_DEVICE)i) != GAMEPAD_FALSE;
        const InputHandle_t handle = (InputHandle_t)i + 1;

        if (device_callbacks && connected != ((reported_devices & bit) != 0)) {
            if (connected) {
                PRINT_DEBUG("gamepad %i connected", i);
                reported_devices |= bit;

                SteamInputDeviceConnected_t data{};
                data.m_ulConnectedDeviceHandle = handle;
                callbacks->addCBResult(data.k_iCallback, &data, sizeof(data));
            } else {
                PRINT_DEBUG("gamepad %i disconnected", i);
                reported_devices &= ~bit;

                SteamInputDeviceDisconnected_t data{};
                data.m_ulDisconnectedDeviceHandle = handle;
                callbacks->addCBResult(data.k_iCallback, &data, sizeof(data));
            }
        }

        if (!connected) {
            reported_configs &= ~bit;
        } else if (!(reported_configs & bit)) {
            reported_configs |= bit;

            SteamInputConfigurationLoaded_t config{};
            config.m_unAppID = settings->get_local_game_id().AppID();
            config.m_ulDeviceHandle = handle;
            config.m_ulMappingCreator = settings->get_local_steam_id();
            config.m_unMajorRevision = 0;
            config.m_unMinorRevision = 0;
            config.m_bUsesSteamInputAPI = !action_handles.empty();
            config.m_bUsesGamepadAPI = false;
            callbacks->addCBResult(config.k_iCallback, &config, sizeof(config));
        }
    }
}

// Enable SteamInputActionEvent_t callbacks. Directly calls your callback function
// for lower latency than standard Steam callbacks. Supports one callback at a time.
// Note: this is called within either SteamInput()->RunFrame or by SteamAPI_RunCallbacks
void Steam_Controller::EnableActionEventCallbacks( SteamInputActionEventCallbackPointer pCallback )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return;
}

// Synchronize API state with the latest Steam Controller inputs available. This
// is performed automatically by SteamAPI_RunCallbacks, but for the absolute lowest
// possible latency, you call this directly before reading controller state.
// true on the frame where the button goes down, a button that is already down when it is first seen doesn't count
static bool gbe_press_edge(bool pressed, bool &was_pressed, bool &state_known)
{
    const bool edge = state_known && pressed && !was_pressed;
    was_pressed = pressed;
    state_known = true;
    return edge;
}

// SCREENSHOT=BACK in a PS4 config is the Share button, it takes a screenshot with the overlay like the hotkey
void Steam_Controller::check_screenshot_action()
{
    if (!settings->controller_settings.screenshot_action) return;

    if (!screenshot_action_searched) {
        screenshot_action_searched = true;
        for (const auto &action : digital_action_handles) {
            if (common_helpers::to_lower(action.first) == "screenshot") {
                screenshot_action_handle = action.second;
                PRINT_DEBUG("found the SCREENSHOT action: '%s'", action.first.c_str());
                break;
            }
        }
    }
    if (!screenshot_action_handle) return;

    for (const auto &controller : controllers) {
        const int device = (int)controller.first - 1;
        if (device < 0 || device >= GAMEPAD_COUNT) continue;

        bool pressed = false;
        if (GamepadIsConnected((GAMEPAD_DEVICE)device)) {
            // same as what the game gets for this action, including the active action set
            const auto data = GetDigitalActionData(controller.first, screenshot_action_handle);
            pressed = data.bActive && data.bState;
        }

        if (!gbe_press_edge(pressed, screenshot_was_pressed[device], screenshot_state_known[device])) continue;

        // same cooldown as the hotkey
        const auto now = std::chrono::steady_clock::now();
        if (now - last_screenshot_time <= std::chrono::seconds(1)) continue;
        last_screenshot_time = now;

        if (!settings->enable_screenshot) {
            PRINT_DEBUG("screenshots are disabled in the overlay settings");
            continue;
        }

        auto client = get_steam_client();
        if (client && client->steam_screenshots && client->steam_screenshots->overlay_take_screenshot) {
            PRINT_DEBUG("controller %i: SCREENSHOT action pressed, taking a screenshot", device);
            client->steam_screenshots->overlay_take_screenshot();
        } else {
            PRINT_DEBUG("controller %i: SCREENSHOT action pressed, but there is no overlay to take a screenshot", device);
        }
    }
}

void Steam_Controller::RunFrame(bool bReservedValue)
{
    std::lock_guard<std::recursive_mutex> lock(global_mutex);
    if (disabled || !initialized) {
        return;
    }
    PRINT_DEBUG_ENTRY();

    GamepadUpdate();
    report_device_changes();
    check_screenshot_action();
}

void Steam_Controller::RunFrame()
{
    RunFrame(true);
}

bool Steam_Controller::GetControllerState( uint32 unControllerIndex, SteamControllerState001_t *pState )
{
    PRINT_DEBUG_TODO();
    return false;
}

// Enumerate currently connected controllers
// handlesOut should point to a STEAM_CONTROLLER_MAX_COUNT sized array of ControllerHandle_t handles
// Returns the number of handles written to handlesOut
int Steam_Controller::GetConnectedControllers( ControllerHandle_t *handlesOut )
{
    PRINT_DEBUG_ENTRY();
    if (!handlesOut) return 0;
    if (disabled) {
        return 0;
    }

    int count = 0;
    if (GamepadIsConnected(GAMEPAD_0)) {*handlesOut = GAMEPAD_0 + 1; ++handlesOut; ++count;};
    if (GamepadIsConnected(GAMEPAD_1)) {*handlesOut = GAMEPAD_1 + 1; ++handlesOut; ++count;};
    if (GamepadIsConnected(GAMEPAD_2)) {*handlesOut = GAMEPAD_2 + 1; ++handlesOut; ++count;};
    if (GamepadIsConnected(GAMEPAD_3)) {*handlesOut = GAMEPAD_3 + 1; ++handlesOut; ++count;};

    PRINT_DEBUG("returned %i connected controllers", count);
    return count;
}


// Invokes the Steam overlay and brings up the binding screen
// Returns false is overlay is disabled / unavailable, or the user is not in Big Picture mode
bool Steam_Controller::ShowBindingPanel( ControllerHandle_t controllerHandle )
{
    PRINT_DEBUG_TODO();
    return false;
}


// ACTION SETS
// Lookup the handle for an Action Set. Best to do this once on startup, and store the handles for all future API calls.
ControllerActionSetHandle_t Steam_Controller::GetActionSetHandle( const char *pszActionSetName )
{
    PRINT_DEBUG("%s", pszActionSetName);
    if (!pszActionSetName) return 0;
    std::string upper_action_name(pszActionSetName);
    std::transform(upper_action_name.begin(), upper_action_name.end(), upper_action_name.begin(),[](unsigned char c){ return std::toupper(c); });

    auto set_handle = action_handles.find(upper_action_name);
    if (set_handle == action_handles.end()) return 0;

    PRINT_DEBUG("%s ret %llu", pszActionSetName, set_handle->second);
    return set_handle->second;
}


// Reconfigure the controller to use the specified action set (ie 'Menu', 'Walk' or 'Drive')
// This is cheap, and can be safely called repeatedly. It's often easier to repeatedly call it in
// your state loops, instead of trying to place it in all of your state transitions.
void Steam_Controller::ActivateActionSet( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetHandle )
{
    PRINT_DEBUG("%llu %llu '%s'%s", controllerHandle, actionSetHandle, gbe_name_of_handle(action_handles, actionSetHandle).c_str(),
                controller_maps.count(actionSetHandle) ? "" : " (not in the loaded config, ignored)");
    if (controllerHandle == STEAM_CONTROLLER_HANDLE_ALL_CONTROLLERS) {
        for (auto & c: controllers) {
            c.second.activate_action_set(actionSetHandle, controller_maps);
        }
    }

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return;

    controller->second.activate_action_set(actionSetHandle, controller_maps);
}

ControllerActionSetHandle_t Steam_Controller::GetCurrentActionSet( ControllerHandle_t controllerHandle )
{
    //TODO: should return zero if no action set specifically activated with ActivateActionSet
    PRINT_DEBUG("%llu", controllerHandle);
    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return 0;

    return controller->second.active_set;
}


void Steam_Controller::ActivateActionSetLayer( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetLayerHandle )
{
    PRINT_DEBUG("controller %llu, layer %llu '%s'%s", controllerHandle, actionSetLayerHandle,
                gbe_name_of_handle(action_handles, actionSetLayerHandle).c_str(),
                controller_maps.count(actionSetLayerHandle) ? "" : " (not in the loaded config, ignored)");

    if (controllerHandle == STEAM_CONTROLLER_HANDLE_ALL_CONTROLLERS) {
        for (auto &c : controllers) c.second.activate_layer(actionSetLayerHandle, controller_maps);
        return;
    }

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return;

    controller->second.activate_layer(actionSetLayerHandle, controller_maps);
}

void Steam_Controller::DeactivateActionSetLayer( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetLayerHandle )
{
    PRINT_DEBUG("controller %llu, layer %llu '%s'", controllerHandle, actionSetLayerHandle,
                gbe_name_of_handle(action_handles, actionSetLayerHandle).c_str());

    if (controllerHandle == STEAM_CONTROLLER_HANDLE_ALL_CONTROLLERS) {
        for (auto &c : controllers) c.second.deactivate_layer(actionSetLayerHandle);
        return;
    }

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return;

    controller->second.deactivate_layer(actionSetLayerHandle);
}

void Steam_Controller::DeactivateAllActionSetLayers( ControllerHandle_t controllerHandle )
{
    PRINT_DEBUG("controller %llu", controllerHandle);

    if (controllerHandle == STEAM_CONTROLLER_HANDLE_ALL_CONTROLLERS) {
        for (auto &c : controllers) c.second.deactivate_all_layers();
        return;
    }

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return;

    controller->second.deactivate_all_layers();
}

int Steam_Controller::GetActiveActionSetLayers( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t *handlesOut )
{
    PRINT_DEBUG("controller %llu", controllerHandle);
    if (!handlesOut) return 0;

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return 0;

    int count = 0;
    for (const auto &layer : controller->second.active_layers) {
        if (count >= STEAM_CONTROLLER_MAX_ACTIVE_LAYERS) break;
        handlesOut[count++] = layer.first;
    }

    return count;
}



// ACTIONS
// Lookup the handle for a digital action. Best to do this once on startup, and store the handles for all future API calls.
ControllerDigitalActionHandle_t Steam_Controller::GetDigitalActionHandle( const char *pszActionName )
{
    PRINT_DEBUG("%s", pszActionName);
    if (!pszActionName) return 0;
    std::string upper_action_name(pszActionName);
    std::transform(upper_action_name.begin(), upper_action_name.end(), upper_action_name.begin(),[](unsigned char c){ return std::toupper(c); });

    auto handle = digital_action_handles.find(upper_action_name);
    if (handle == digital_action_handles.end()) {
        //apparently GetDigitalActionHandle also works with analog handles
        handle = analog_action_handles.find(upper_action_name);
        if (handle == analog_action_handles.end()) return 0;
    }

    PRINT_DEBUG("%s ret %llu", pszActionName, handle->second);
    return handle->second;
}


// On a pad without a touchpad the Back button is also the fallback of CLICK. If the active action set (or one of its layers)
// uses CLICK, the Back button belongs to CLICK there: the actions that are only bound to BACK
// (for example the Share button of a PlayStation config) must not fire together with it.
static bool gbe_back_belongs_to_click(bool pad_has_touchpad, const std::set<int> &action_buttons, Controller_Action &controller)
{
    if (pad_has_touchpad) return false;
    if (!action_buttons.count(BUTTON_BACK) || action_buttons.count(BUTTON_TOUCHPAD_CLICK)) return false;

    return controller.binds_digital(BUTTON_TOUCHPAD_CLICK);
}

// Returns the current state of the supplied digital game action
ControllerDigitalActionData_t Steam_Controller::GetDigitalActionData( ControllerHandle_t controllerHandle, ControllerDigitalActionHandle_t digitalActionHandle )
{
    PRINT_DEBUG("%llu %llu", controllerHandle, digitalActionHandle);
    ControllerDigitalActionData_t digitalData;
    digitalData.bActive = false;
    digitalData.bState = false;

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return digitalData;

    std::set<int> buttons = controller->second.button_id(digitalActionHandle);
    if (!buttons.size()) {
#ifndef EMU_RELEASE_BUILD
        // log it once: the game asks for an action that has no binding in the action set that is active
        static std::set<std::pair<ControllerActionSetHandle_t, ControllerDigitalActionHandle_t>> logged_unbound{};
        if (logged_unbound.insert({controller->second.active_set, digitalActionHandle}).second) {
            std::string in_sets{};
            for (const auto &map : controller_maps) {
                if (map.second.active_digital.count(digitalActionHandle)) in_sets += " '" + gbe_name_of_handle(action_handles, map.first) + "'";
            }
            PRINT_DEBUG("action '%s' is not bound in the active action set '%s', it is bound in:%s",
                        gbe_name_of_handle(digital_action_handles, digitalActionHandle).c_str(),
                        gbe_name_of_handle(action_handles, controller->second.active_set).c_str(),
                        in_sets.empty() ? " (no action set)" : in_sets.c_str());
        }
#endif
        return digitalData;
    }
    digitalData.bActive = true;

    GAMEPAD_DEVICE device = (GAMEPAD_DEVICE)(controllerHandle - 1);
    const bool pad_has_touchpad = gbe_use_sdl && sdl_pad::has_touchpad((int)device);
    const bool back_is_click = gbe_back_belongs_to_click(pad_has_touchpad, buttons, controller->second);

    for (auto button : buttons) {
        bool pressed = false;
        if (button == BUTTON_BACK && back_is_click) {
            // handled by CLICK of the active action set
            continue;
        }
        if (button < BUTTON_COUNT) {
            pressed = GamepadButtonDown(device, (GAMEPAD_BUTTON)button);
        } else {
            switch (button) {
                case BUTTON_TOUCHPAD_CLICK:
                    if (pad_has_touchpad) {
                        pressed = sdl_pad::extra_button_down((int)device, sdl_pad::EXTRA_TOUCHPAD_CLICK);
                    } else {
                        // a pad without a touchpad uses its Back button (this is also the glyph that is shown for it)
                        pressed = GamepadButtonDown(device, BUTTON_BACK);
                    }
                    break;
                case BUTTON_TOUCHPAD_TOUCH:
                    pressed = gbe_use_sdl && sdl_pad::extra_button_down((int)device, sdl_pad::EXTRA_TOUCHPAD_TOUCH);
                    break;
                case BUTTON_MISC1:
                    pressed = gbe_use_sdl && sdl_pad::extra_button_down((int)device, sdl_pad::EXTRA_MISC1);
                    break;
                case BUTTON_LPADDLE1:
                    pressed = gbe_use_sdl && sdl_pad::extra_button_down((int)device, sdl_pad::EXTRA_LEFT_PADDLE1);
                    break;
                case BUTTON_LPADDLE2:
                    pressed = gbe_use_sdl && sdl_pad::extra_button_down((int)device, sdl_pad::EXTRA_LEFT_PADDLE2);
                    break;
                case BUTTON_RPADDLE1:
                    pressed = gbe_use_sdl && sdl_pad::extra_button_down((int)device, sdl_pad::EXTRA_RIGHT_PADDLE1);
                    break;
                case BUTTON_RPADDLE2:
                    pressed = gbe_use_sdl && sdl_pad::extra_button_down((int)device, sdl_pad::EXTRA_RIGHT_PADDLE2);
                    break;
                case BUTTON_LTRIGGER:
                    pressed = GamepadTriggerLength(device, TRIGGER_LEFT) > 0.8;
                    break;
                case BUTTON_RTRIGGER:
                    pressed = GamepadTriggerLength(device, TRIGGER_RIGHT) > 0.8;
                    break;
                case BUTTON_STICK_LEFT_UP:
                case BUTTON_STICK_LEFT_DOWN:
                case BUTTON_STICK_LEFT_LEFT:
                case BUTTON_STICK_LEFT_RIGHT: {
                    float x = 0, y = 0, len = GamepadStickLength(device, STICK_LEFT);
                    GamepadStickNormXY(device, STICK_LEFT, &x, &y);
                    x *= len;
                    y *= len;
                    if (button == BUTTON_STICK_LEFT_UP) pressed = y > DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_LEFT_DOWN) pressed = y < -DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_LEFT_RIGHT) pressed = x > DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_LEFT_LEFT) pressed = x < -DEADZONE_BUTTON_STICK;
                    break;
                }
                case BUTTON_STICK_RIGHT_UP:
                case BUTTON_STICK_RIGHT_DOWN:
                case BUTTON_STICK_RIGHT_LEFT:
                case BUTTON_STICK_RIGHT_RIGHT: {
                    float x = 0, y = 0, len = GamepadStickLength(device, STICK_RIGHT);
                    GamepadStickNormXY(device, STICK_RIGHT, &x, &y);
                    x *= len;
                    y *= len;
                    if (button == BUTTON_STICK_RIGHT_UP) pressed = y > DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_RIGHT_DOWN) pressed = y < -DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_RIGHT_RIGHT) pressed = x > DEADZONE_BUTTON_STICK;
                    if (button == BUTTON_STICK_RIGHT_LEFT) pressed = x < -DEADZONE_BUTTON_STICK;
                    break;
                }
                default:
                    break;
            }
        }

        if (pressed) {
            digitalData.bState = true;
            break;
        }
    }

    return digitalData;
}


// ---- origin translation (XBox360 layout -> other controller families) ----
// All origins generated internally are in the XBox360 layout, these are translated
// to the family selected by 'type=' in configs.app.ini [app::controller]
#define GBE_ORIGIN_ROW(P, FS, FE, FW, FN, START, BACK) { \
    k_EInputActionOrigin_##P##_##FS, k_EInputActionOrigin_##P##_##FE, k_EInputActionOrigin_##P##_##FW, k_EInputActionOrigin_##P##_##FN, \
    k_EInputActionOrigin_##P##_LeftBumper, k_EInputActionOrigin_##P##_RightBumper, \
    k_EInputActionOrigin_##P##_##START, k_EInputActionOrigin_##P##_##BACK, \
    k_EInputActionOrigin_##P##_LeftTrigger_Pull, k_EInputActionOrigin_##P##_LeftTrigger_Click, \
    k_EInputActionOrigin_##P##_RightTrigger_Pull, k_EInputActionOrigin_##P##_RightTrigger_Click, \
    k_EInputActionOrigin_##P##_LeftStick_Move, k_EInputActionOrigin_##P##_LeftStick_Click, \
    k_EInputActionOrigin_##P##_LeftStick_DPadNorth, k_EInputActionOrigin_##P##_LeftStick_DPadSouth, \
    k_EInputActionOrigin_##P##_LeftStick_DPadWest, k_EInputActionOrigin_##P##_LeftStick_DPadEast, \
    k_EInputActionOrigin_##P##_RightStick_Move, k_EInputActionOrigin_##P##_RightStick_Click, \
    k_EInputActionOrigin_##P##_RightStick_DPadNorth, k_EInputActionOrigin_##P##_RightStick_DPadSouth, \
    k_EInputActionOrigin_##P##_RightStick_DPadWest, k_EInputActionOrigin_##P##_RightStick_DPadEast, \
    k_EInputActionOrigin_##P##_DPad_North, k_EInputActionOrigin_##P##_DPad_South, \
    k_EInputActionOrigin_##P##_DPad_West, k_EInputActionOrigin_##P##_DPad_East, \
    k_EInputActionOrigin_##P##_DPad_Move }

// order = layout of the XBox360 block, from k_EInputActionOrigin_XBox360_A to k_EInputActionOrigin_XBox360_DPad_Move
static constexpr int GBE_XBOX360_BLOCK_SIZE = 29;
static const EInputActionOrigin gbe_origins_xbox360[GBE_XBOX360_BLOCK_SIZE] = GBE_ORIGIN_ROW(XBox360, A, B, X, Y, Start, Back);
static const EInputActionOrigin gbe_origins_xboxone[GBE_XBOX360_BLOCK_SIZE] = GBE_ORIGIN_ROW(XBoxOne, A, B, X, Y, Menu, View);
// face buttons are mapped by position: south, east, west, north
static const EInputActionOrigin gbe_origins_ps4[GBE_XBOX360_BLOCK_SIZE] = GBE_ORIGIN_ROW(PS4, X, Circle, Square, Triangle, Options, Share);
static const EInputActionOrigin gbe_origins_ps5[GBE_XBOX360_BLOCK_SIZE] = GBE_ORIGIN_ROW(PS5, X, Circle, Square, Triangle, Option, Create);
static const EInputActionOrigin gbe_origins_switch[GBE_XBOX360_BLOCK_SIZE] = GBE_ORIGIN_ROW(Switch, B, A, Y, X, Plus, Minus);

static const EInputActionOrigin* gbe_origin_table_for_type(ESteamInputType type)
{
    switch (type) {
        case k_ESteamInputType_PS3Controller:
        case k_ESteamInputType_PS4Controller:       return gbe_origins_ps4;
        case k_ESteamInputType_PS5Controller:       return gbe_origins_ps5;
        case k_ESteamInputType_XBoxOneController:   return gbe_origins_xboxone;
        case k_ESteamInputType_SwitchProController: return gbe_origins_switch;
        default:                                    return gbe_origins_xbox360;
    }
}

// returns the origin unchanged if it isn't in the XBox360 block
// back_as_touchpad: on PlayStation types show the touchpad click instead of Share/Create for the Back button
static EInputActionOrigin gbe_translate_xbox360_origin(ESteamInputType type, EInputActionOrigin origin, bool back_as_touchpad = false)
{
    long idx = (long)origin - (long)k_EInputActionOrigin_XBox360_A;
    if (idx < 0 || idx >= GBE_XBOX360_BLOCK_SIZE) return origin;

    if (back_as_touchpad && origin == k_EInputActionOrigin_XBox360_Back) {
        switch (type) {
            case k_ESteamInputType_PS3Controller:
            case k_ESteamInputType_PS4Controller: return k_EInputActionOrigin_PS4_CenterPad_Click;
            case k_ESteamInputType_PS5Controller: return k_EInputActionOrigin_PS5_CenterPad_Click;
            default: break;
        }
    }

    return gbe_origin_table_for_type(type)[idx];
}

// reverse lookup, used to find a glyph file for non-XBox360 origins
static EInputActionOrigin gbe_origin_to_xbox360(EInputActionOrigin origin)
{
    if (origin == k_EInputActionOrigin_PS4_CenterPad_Click || origin == k_EInputActionOrigin_PS5_CenterPad_Click) {
        return k_EInputActionOrigin_XBox360_Back;
    }

    static const EInputActionOrigin* const tables[] = { gbe_origins_xboxone, gbe_origins_ps4, gbe_origins_ps5, gbe_origins_switch };
    for (auto t : tables) {
        for (int i = 0; i < GBE_XBOX360_BLOCK_SIZE; ++i) {
            if (t[i] == origin) return (EInputActionOrigin)((long)k_EInputActionOrigin_XBox360_A + i);
        }
    }
    return origin;
}

// origins of the buttons that only exist on some controller families, already for the final type
// the touchpad click of a pad without a touchpad is shown as its Back button
static EInputActionOrigin gbe_extra_button_origin(ESteamInputType type, int button)
{
    switch (button) {
        case BUTTON_TOUCHPAD_CLICK:
            if (type == k_ESteamInputType_PS3Controller || type == k_ESteamInputType_PS4Controller) return k_EInputActionOrigin_PS4_CenterPad_Click;
            if (type == k_ESteamInputType_PS5Controller) return k_EInputActionOrigin_PS5_CenterPad_Click;
            return gbe_translate_xbox360_origin(type, k_EInputActionOrigin_XBox360_Back);
        case BUTTON_TOUCHPAD_TOUCH:
            if (type == k_ESteamInputType_PS3Controller || type == k_ESteamInputType_PS4Controller) return k_EInputActionOrigin_PS4_CenterPad_Touch;
            if (type == k_ESteamInputType_PS5Controller) return k_EInputActionOrigin_PS5_CenterPad_Touch;
            return k_EInputActionOrigin_None;
        case BUTTON_MISC1:
            if (type == k_ESteamInputType_PS5Controller) return k_EInputActionOrigin_PS5_Mute;
            if (type == k_ESteamInputType_XBoxOneController) return k_EInputActionOrigin_XBoxOne_Share;
            if (type == k_ESteamInputType_SwitchProController) return k_EInputActionOrigin_Switch_Capture;
            return k_EInputActionOrigin_None;
        // only the Xbox One controller has glyphs for its paddles
        case BUTTON_LPADDLE1:
            return type == k_ESteamInputType_XBoxOneController ? k_EInputActionOrigin_XBoxOne_LeftGrip_Upper : k_EInputActionOrigin_None;
        case BUTTON_LPADDLE2:
            return type == k_ESteamInputType_XBoxOneController ? k_EInputActionOrigin_XBoxOne_LeftGrip_Lower : k_EInputActionOrigin_None;
        case BUTTON_RPADDLE1:
            return type == k_ESteamInputType_XBoxOneController ? k_EInputActionOrigin_XBoxOne_RightGrip_Upper : k_EInputActionOrigin_None;
        case BUTTON_RPADDLE2:
            return type == k_ESteamInputType_XBoxOneController ? k_EInputActionOrigin_XBoxOne_RightGrip_Lower : k_EInputActionOrigin_None;
        default:
            return k_EInputActionOrigin_None;
    }
}

// Get the origin(s) for a digital action within an action set. Returns the number of origins supplied in originsOut. Use this to display the appropriate on-screen prompt for the action.
// originsOut should point to a STEAM_CONTROLLER_MAX_ORIGINS sized array of EControllerActionOrigin handles
int Steam_Controller::GetDigitalActionOrigins( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetHandle, ControllerDigitalActionHandle_t digitalActionHandle, EControllerActionOrigin *originsOut )
{
    PRINT_DEBUG_ENTRY();
    EInputActionOrigin origins[STEAM_CONTROLLER_MAX_ORIGINS];
    int ret = GetDigitalActionOrigins(controllerHandle, actionSetHandle, digitalActionHandle, origins );
    for (int i = 0; i < ret; ++i) {
        originsOut[i] = (EControllerActionOrigin)(origins[i] - ((long)k_EInputActionOrigin_XBox360_A - (long)k_EControllerActionOrigin_XBox360_A));
    }

    return ret;
}

int Steam_Controller::GetDigitalActionOrigins( InputHandle_t inputHandle, InputActionSetHandle_t actionSetHandle, InputDigitalActionHandle_t digitalActionHandle, EInputActionOrigin *originsOut )
{
    PRINT_DEBUG_ENTRY();
    auto controller = controllers.find(inputHandle);
    if (controller == controllers.end()) return 0;

    auto map = controller_maps.find(actionSetHandle);
    if (map == controller_maps.end()) return 0;

    auto a = map->second.active_digital.find(digitalActionHandle);
    if (a == map->second.active_digital.end()) return 0;

#ifndef EMU_RELEASE_BUILD
    {
        // log it once: which action set the game asks the glyphs of
        static std::set<std::pair<ControllerActionSetHandle_t, ControllerDigitalActionHandle_t>> logged_origins{};
        if (logged_origins.insert({actionSetHandle, digitalActionHandle}).second) {
            PRINT_DEBUG("glyphs of action '%s' requested for action set '%s' (active set of the controller: '%s')",
                        gbe_name_of_handle(digital_action_handles, digitalActionHandle).c_str(),
                        gbe_name_of_handle(action_handles, actionSetHandle).c_str(),
                        gbe_name_of_handle(action_handles, controller->second.active_set).c_str());
        }
    }
#endif

    const ESteamInputType type = GetInputTypeForHandle(inputHandle);
    // origins that are already for the final controller type, these are not translated
    bool is_final[STEAM_INPUT_MAX_ORIGINS] = {};

    int count = 0;
    for (auto button: a->second) {
        switch (button) {
            case BUTTON_A:
                originsOut[count] = k_EInputActionOrigin_XBox360_A;
                break;
            case BUTTON_B:
                originsOut[count] = k_EInputActionOrigin_XBox360_B;
                break;
            case BUTTON_X:
                originsOut[count] = k_EInputActionOrigin_XBox360_X;
                break;
            case BUTTON_Y:
                originsOut[count] = k_EInputActionOrigin_XBox360_Y;
                break;
            case BUTTON_LEFT_SHOULDER:
                originsOut[count] = k_EInputActionOrigin_XBox360_LeftBumper;
                break;
            case BUTTON_RIGHT_SHOULDER:
                originsOut[count] = k_EInputActionOrigin_XBox360_RightBumper;
                break;
            case BUTTON_START:
                originsOut[count] = k_EInputActionOrigin_XBox360_Start;
                break;
            case BUTTON_BACK:
                originsOut[count] = k_EInputActionOrigin_XBox360_Back;
                break;
            case BUTTON_LTRIGGER:
                originsOut[count] = k_EInputActionOrigin_XBox360_LeftTrigger_Click;
                break;
            case BUTTON_RTRIGGER:
                originsOut[count] = k_EInputActionOrigin_XBox360_RightTrigger_Click;
                break;
            case BUTTON_LEFT_THUMB:
                originsOut[count] = k_EInputActionOrigin_XBox360_LeftStick_Click;
                break;
            case BUTTON_RIGHT_THUMB:
                originsOut[count] = k_EInputActionOrigin_XBox360_RightStick_Click;
                break;

            case BUTTON_STICK_LEFT_UP:
                originsOut[count] = k_EInputActionOrigin_XBox360_LeftStick_DPadNorth;
                break;
            case BUTTON_STICK_LEFT_DOWN:
                originsOut[count] = k_EInputActionOrigin_XBox360_LeftStick_DPadSouth;
                break;
            case BUTTON_STICK_LEFT_LEFT:
                originsOut[count] = k_EInputActionOrigin_XBox360_LeftStick_DPadWest;
                break;
            case BUTTON_STICK_LEFT_RIGHT:
                originsOut[count] = k_EInputActionOrigin_XBox360_LeftStick_DPadEast;
                break;

            case BUTTON_STICK_RIGHT_UP:
                originsOut[count] = k_EInputActionOrigin_XBox360_RightStick_DPadNorth;
                break;
            case BUTTON_STICK_RIGHT_DOWN:
                originsOut[count] = k_EInputActionOrigin_XBox360_RightStick_DPadSouth;
                break;
            case BUTTON_STICK_RIGHT_LEFT:
                originsOut[count] = k_EInputActionOrigin_XBox360_RightStick_DPadWest;
                break;
            case BUTTON_STICK_RIGHT_RIGHT:
                originsOut[count] = k_EInputActionOrigin_XBox360_RightStick_DPadEast;
                break;

            case BUTTON_DPAD_UP:
                originsOut[count] = k_EInputActionOrigin_XBox360_DPad_North;
                break;
            case BUTTON_DPAD_DOWN:
                originsOut[count] = k_EInputActionOrigin_XBox360_DPad_South;
                break;
            case BUTTON_DPAD_LEFT:
                originsOut[count] = k_EInputActionOrigin_XBox360_DPad_West;
                break;
            case BUTTON_DPAD_RIGHT:
                originsOut[count] = k_EInputActionOrigin_XBox360_DPad_East;
                break;

            case BUTTON_TOUCHPAD_CLICK:
            case BUTTON_TOUCHPAD_TOUCH:
            case BUTTON_MISC1:
            case BUTTON_LPADDLE1:
            case BUTTON_LPADDLE2:
            case BUTTON_RPADDLE1:
            case BUTTON_RPADDLE2:
                originsOut[count] = gbe_extra_button_origin(type, button);
                // a button without a glyph on this controller type gives no origin at all
                if (originsOut[count] == k_EInputActionOrigin_None) continue;
                is_final[count] = true;
                break;

            default:
                originsOut[count] = k_EInputActionOrigin_None;
                break;
        }

        ++count;
        if (count >= STEAM_INPUT_MAX_ORIGINS) {
            break;
        }
    }

    for (int i = 0; i < count; ++i) {
        if (!is_final[i]) originsOut[i] = gbe_translate_xbox360_origin(type, originsOut[i], settings->controller_settings.back_as_touchpad);
    }

    return count;
}

// Returns a localized string (from Steam's language setting) for the user-facing action name corresponding to the specified handle
const char* Steam_Controller::GetStringForDigitalActionName( InputDigitalActionHandle_t eActionHandle )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return "Button String";
}

// Lookup the handle for an analog action. Best to do this once on startup, and store the handles for all future API calls.
ControllerAnalogActionHandle_t Steam_Controller::GetAnalogActionHandle( const char *pszActionName )
{
    PRINT_DEBUG("%s", pszActionName);
    if (!pszActionName) return 0;
    std::string upper_action_name(pszActionName);
    std::transform(upper_action_name.begin(), upper_action_name.end(), upper_action_name.begin(),[](unsigned char c){ return std::toupper(c); });

    auto handle = analog_action_handles.find(upper_action_name);
    if (handle == analog_action_handles.end()) return 0;

    return handle->second;
}


// Returns the current state of these supplied analog game action
ControllerAnalogActionData_t Steam_Controller::GetAnalogActionData( ControllerHandle_t controllerHandle, ControllerAnalogActionHandle_t analogActionHandle )
{
    PRINT_DEBUG("%llu %llu", controllerHandle, analogActionHandle);
    GAMEPAD_DEVICE device = (GAMEPAD_DEVICE)(controllerHandle - 1);

    ControllerAnalogActionData_t data;
    data.eMode = k_EInputSourceMode_None;
    data.x = data.y = 0;
    data.bActive = false;

    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return data;

    auto analog = controller->second.analog_id(analogActionHandle);
    if (!analog.first.size()) return data;

    data.bActive = true;
    data.eMode = analog.second;

    for (auto a : analog.first) {
        if (a >= JOY_ID_START) {
            int joystick_id = a - JOY_ID_START;
            if (joystick_id == STICK_DPAD) {
                int mov_y = (int)GamepadButtonDown(device, BUTTON_DPAD_UP) - (int)GamepadButtonDown(device, BUTTON_DPAD_DOWN);
                int mov_x = (int)GamepadButtonDown(device, BUTTON_DPAD_RIGHT) - (int)GamepadButtonDown(device, BUTTON_DPAD_LEFT);
                if (mov_y || mov_x) {
                    data.x = static_cast<float>(mov_x);
                    data.y = static_cast<float>(mov_y);
                    float length = 1.0f / std::sqrt(data.x * data.x + data.y * data.y);
                    data.x = data.x * length;
                    data.y = data.y * length;
                }
            } else {
                GamepadStickNormXY(device, (GAMEPAD_STICK) joystick_id, &data.x, &data.y);
                float length = GamepadStickLength(device, (GAMEPAD_STICK) joystick_id);
                data.x = data.x * length;
                data.y = data.y * length;
            }
        } else {
            data.x = GamepadTriggerLength(device, (GAMEPAD_TRIGGER) a);
        }

        if (data.x || data.y) {
            break;
        }
    }

    return data;
}


// Get the origin(s) for an analog action within an action set. Returns the number of origins supplied in originsOut. Use this to display the appropriate on-screen prompt for the action.
// originsOut should point to a STEAM_CONTROLLER_MAX_ORIGINS sized array of EControllerActionOrigin handles
int Steam_Controller::GetAnalogActionOrigins( ControllerHandle_t controllerHandle, ControllerActionSetHandle_t actionSetHandle, ControllerAnalogActionHandle_t analogActionHandle, EControllerActionOrigin *originsOut )
{
    PRINT_DEBUG_ENTRY();
    EInputActionOrigin origins[STEAM_CONTROLLER_MAX_ORIGINS];
    int ret = GetAnalogActionOrigins(controllerHandle, actionSetHandle, analogActionHandle, origins );
    for (int i = 0; i < ret; ++i) {
        originsOut[i] = (EControllerActionOrigin)(origins[i] - ((long)k_EInputActionOrigin_XBox360_A - (long)k_EControllerActionOrigin_XBox360_A));
    }

    return ret;
}

int Steam_Controller::GetAnalogActionOrigins( InputHandle_t inputHandle, InputActionSetHandle_t actionSetHandle, InputAnalogActionHandle_t analogActionHandle, EInputActionOrigin *originsOut )
{
    PRINT_DEBUG_ENTRY();
    auto controller = controllers.find(inputHandle);
    if (controller == controllers.end()) return 0;

    auto map = controller_maps.find(actionSetHandle);
    if (map == controller_maps.end()) return 0;

    auto a = map->second.active_analog.find(analogActionHandle);
    if (a == map->second.active_analog.end()) return 0;

    int count = 0;
    for (auto b: a->second.first) {
        switch (b) {
            case TRIGGER_LEFT:
                originsOut[count] = k_EInputActionOrigin_XBox360_LeftTrigger_Pull;
                break;
            case TRIGGER_RIGHT:
                originsOut[count] = k_EInputActionOrigin_XBox360_RightTrigger_Pull;
                break;
            case STICK_LEFT + JOY_ID_START:
                originsOut[count] = k_EInputActionOrigin_XBox360_LeftStick_Move;
                break;
            case STICK_RIGHT + JOY_ID_START:
                originsOut[count] = k_EInputActionOrigin_XBox360_RightStick_Move;
                break;
            case STICK_DPAD + JOY_ID_START:
                originsOut[count] = k_EInputActionOrigin_XBox360_DPad_Move;
                break;
            default:
                originsOut[count] = k_EInputActionOrigin_None;
                break;
        }

        ++count;
        if (count >= STEAM_INPUT_MAX_ORIGINS) {
            break;
        }
    }

    {
        const ESteamInputType type = GetInputTypeForHandle(inputHandle);
        for (int i = 0; i < count; ++i) originsOut[i] = gbe_translate_xbox360_origin(type, originsOut[i], settings->controller_settings.back_as_touchpad);
    }

    return count;
}

    
void Steam_Controller::StopAnalogActionMomentum( ControllerHandle_t controllerHandle, ControllerAnalogActionHandle_t eAction )
{
    PRINT_DEBUG("%llu %llu", controllerHandle, eAction);
}


// Trigger a haptic pulse on a controller
void Steam_Controller::TriggerHapticPulse( ControllerHandle_t controllerHandle, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec )
{
    PRINT_DEBUG_TODO();
}

// Trigger a haptic pulse on a controller
void Steam_Controller::Legacy_TriggerHapticPulse( InputHandle_t inputHandle, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec )
{
    PRINT_DEBUG_TODO();
    TriggerHapticPulse(inputHandle, eTargetPad, usDurationMicroSec );
}

void Steam_Controller::TriggerHapticPulse( uint32 unControllerIndex, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec )
{
    PRINT_DEBUG("old");
    // explicit ControllerHandle_t, otherwise this overload calls itself forever; handle = index + 1 (see GetControllerForGamepadIndex)
    TriggerHapticPulse(static_cast<ControllerHandle_t>(unControllerIndex) + 1, eTargetPad, usDurationMicroSec );
}

// Trigger a pulse with a duty cycle of usDurationMicroSec / usOffMicroSec, unRepeat times.
// nFlags is currently unused and reserved for future use.
void Steam_Controller::TriggerRepeatedHapticPulse( ControllerHandle_t controllerHandle, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec, unsigned short usOffMicroSec, unsigned short unRepeat, unsigned int nFlags )
{
    PRINT_DEBUG_TODO();
}

void Steam_Controller::Legacy_TriggerRepeatedHapticPulse( InputHandle_t inputHandle, ESteamControllerPad eTargetPad, unsigned short usDurationMicroSec, unsigned short usOffMicroSec, unsigned short unRepeat, unsigned int nFlags )
{
    PRINT_DEBUG_TODO();
    TriggerRepeatedHapticPulse(inputHandle, eTargetPad, usDurationMicroSec, usOffMicroSec, unRepeat, nFlags);
}


// Send a haptic pulse, works on Steam Deck and Steam Controller devices
void Steam_Controller::TriggerSimpleHapticEvent( InputHandle_t inputHandle, EControllerHapticLocation eHapticLocation, uint8 nIntensity, char nGainDB, uint8 nOtherIntensity, char nOtherGainDB )
{
    PRINT_DEBUG_TODO();
}

// Tigger a vibration event on supported controllers.  
void Steam_Controller::TriggerVibration( ControllerHandle_t controllerHandle, unsigned short usLeftSpeed, unsigned short usRightSpeed )
{
    PRINT_DEBUG("%hu %hu", usLeftSpeed, usRightSpeed);
    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return;

    unsigned int rumble_length_ms = 0;

#if defined(__linux__)
    //FIXME: shadow of the tomb raider on linux doesn't seem to turn off the rumble so I made it expire after 100ms. Need to check if this is how linux steam actually behaves.
    rumble_length_ms = 100;
#endif

    unsigned gamepad_device = static_cast<unsigned int>(controllerHandle - 1);
    if (gamepad_device > GAMEPAD_COUNT) return;
    rumble_thread_data->rumble_mutex.lock();
    rumble_thread_data->data[gamepad_device].new_data = true;
    rumble_thread_data->data[gamepad_device].left = usLeftSpeed;
    rumble_thread_data->data[gamepad_device].right = usRightSpeed;
    rumble_thread_data->data[gamepad_device].rumble_length_ms = rumble_length_ms;
    rumble_thread_data->rumble_mutex.unlock();
    rumble_thread_data->rumble_thread_cv.notify_one();
}

// Trigger a vibration event on supported controllers including Xbox trigger impulse rumble - Steam will translate these commands into haptic pulses for Steam Controllers
void Steam_Controller::TriggerVibrationExtended( InputHandle_t inputHandle, unsigned short usLeftSpeed, unsigned short usRightSpeed, unsigned short usLeftTriggerSpeed, unsigned short usRightTriggerSpeed )
{
    PRINT_DEBUG_TODO();
    TriggerVibration(inputHandle, usLeftSpeed, usRightSpeed);
    //TODO trigger impulse rumbles
}

// Set the controller LED color on supported controllers.  
void Steam_Controller::SetLEDColor( ControllerHandle_t controllerHandle, uint8 nColorR, uint8 nColorG, uint8 nColorB, unsigned int nFlags )
{
    PRINT_DEBUG_TODO();
}


// Returns the associated gamepad index for the specified controller, if emulating a gamepad
int Steam_Controller::GetGamepadIndexForController( ControllerHandle_t ulControllerHandle )
{
    PRINT_DEBUG_ENTRY();
    auto controller = controllers.find(ulControllerHandle);
    if (controller == controllers.end()) return -1;

    return static_cast<int>(ulControllerHandle) - 1;
}


// Returns the associated controller handle for the specified emulated gamepad
ControllerHandle_t Steam_Controller::GetControllerForGamepadIndex( int nIndex )
{
    PRINT_DEBUG("%i", nIndex);
    ControllerHandle_t out = nIndex + 1;
    auto controller = controllers.find(out);
    if (controller == controllers.end()) return 0;
    return out;
}


// Returns raw motion data from the specified controller
ControllerMotionData_t Steam_Controller::GetMotionData( ControllerHandle_t controllerHandle )
{
    PRINT_DEBUG_TODO();
    ControllerMotionData_t data = {};
    return data;
}


// Attempt to display origins of given action in the controller HUD, for the currently active action set
// Returns false is overlay is disabled / unavailable, or the user is not in Big Picture mode
bool Steam_Controller::ShowDigitalActionOrigins( ControllerHandle_t controllerHandle, ControllerDigitalActionHandle_t digitalActionHandle, float flScale, float flXPosition, float flYPosition )
{
    PRINT_DEBUG_TODO();
    return true;
}

bool Steam_Controller::ShowAnalogActionOrigins( ControllerHandle_t controllerHandle, ControllerAnalogActionHandle_t analogActionHandle, float flScale, float flXPosition, float flYPosition )
{
    PRINT_DEBUG_TODO();
    return true;
}


// Returns a localized string (from Steam's language setting) for the specified origin
const char* Steam_Controller::GetStringForActionOrigin( EControllerActionOrigin eOrigin )
{
    PRINT_DEBUG_TODO();
    return "Button String";
}

const char* Steam_Controller::GetStringForActionOrigin( EInputActionOrigin eOrigin )
{
    PRINT_DEBUG_TODO();
    return "Button String";
}

// Returns a localized string (from Steam's language setting) for the user-facing action name corresponding to the specified handle
const char* Steam_Controller::GetStringForAnalogActionName( InputAnalogActionHandle_t eActionHandle )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return "Button String";
}

// Get a local path to art for on-screen glyph for a particular origin 
const char* Steam_Controller::GetGlyphForActionOrigin( EControllerActionOrigin eOrigin )
{
    PRINT_DEBUG("%i", eOrigin);

    if (steamcontroller_glyphs.empty()) {
        std::string dir = settings->glyphs_directory;
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_A] = dir + "button_a.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_B] = dir + "button_b.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_X] = dir + "button_x.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_Y] = dir + "button_y.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftBumper] = dir + "shoulder_l.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightBumper] = dir + "shoulder_r.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_Start] = dir + "xbox_button_start.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_Back] = dir + "xbox_button_select.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftTrigger_Pull] = dir + "trigger_l_pull.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftTrigger_Click] = dir + "trigger_l_click.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightTrigger_Pull] = dir + "trigger_r_pull.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightTrigger_Click] = dir + "trigger_r_click.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_Move] = dir + "stick_l_move.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_Click] = dir + "stick_l_click.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_DPadNorth] = dir + "stick_dpad_n.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_DPadSouth] = dir + "stick_dpad_s.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_DPadWest] = dir + "stick_dpad_w.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_LeftStick_DPadEast] = dir + "stick_dpad_e.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_Move] = dir + "stick_r_move.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_Click] = dir + "stick_r_click.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_DPadNorth] = dir + "stick_dpad_n.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_DPadSouth] = dir + "stick_dpad_s.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_DPadWest] = dir + "stick_dpad_w.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_RightStick_DPadEast] = dir + "stick_dpad_e.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_North] = dir + "xbox_button_dpad_n.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_South] = dir + "xbox_button_dpad_s.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_West] = dir + "xbox_button_dpad_w.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_East] = dir + "xbox_button_dpad_e.png";
        steamcontroller_glyphs[k_EControllerActionOrigin_XBox360_DPad_Move] = dir + "xbox_button_dpad_move.png";
    }

    auto glyph = steamcontroller_glyphs.find(eOrigin);
    if (glyph == steamcontroller_glyphs.end()) return "";
    return glyph->second.c_str();
}

const char* Steam_Controller::GetGlyphForActionOrigin( EInputActionOrigin eOrigin )
{
    PRINT_DEBUG("steaminput %i", eOrigin);
    if (steaminput_glyphs.empty()) {
        std::string dir = settings->glyphs_directory;
        steaminput_glyphs[k_EInputActionOrigin_XBox360_A] = dir + "button_a.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_B] = dir + "button_b.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_X] = dir + "button_x.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_Y] = dir + "button_y.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftBumper] = dir + "shoulder_l.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightBumper] = dir + "shoulder_r.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_Start] = dir + "xbox_button_start.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_Back] = dir + "xbox_button_select.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftTrigger_Pull] = dir + "trigger_l_pull.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftTrigger_Click] = dir + "trigger_l_click.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightTrigger_Pull] = dir + "trigger_r_pull.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightTrigger_Click] = dir + "trigger_r_click.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_Move] = dir + "stick_l_move.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_Click] = dir + "stick_l_click.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_DPadNorth] = dir + "stick_dpad_n.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_DPadSouth] = dir + "stick_dpad_s.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_DPadWest] = dir + "stick_dpad_w.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_LeftStick_DPadEast] = dir + "stick_dpad_e.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_Move] = dir + "stick_r_move.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_Click] = dir + "stick_r_click.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_DPadNorth] = dir + "stick_dpad_n.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_DPadSouth] = dir + "stick_dpad_s.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_DPadWest] = dir + "stick_dpad_w.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_RightStick_DPadEast] = dir + "stick_dpad_e.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_North] = dir + "xbox_button_dpad_n.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_South] = dir + "xbox_button_dpad_s.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_West] = dir + "xbox_button_dpad_w.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_East] = dir + "xbox_button_dpad_e.png";
        steaminput_glyphs[k_EInputActionOrigin_XBox360_DPad_Move] = dir + "xbox_button_dpad_move.png";
        //steaminput_glyphs[] = dir + "";
    }

    auto glyph = steaminput_glyphs.find(eOrigin);
    if (glyph == steaminput_glyphs.end()) {
        // non XBox360 origin (e.g. type=PS4): use the XBox360 glyph file as a fallback
        glyph = steaminput_glyphs.find((EInputActionOrigin)gbe_origin_to_xbox360((EInputActionOrigin)eOrigin));
    }
    if (glyph == steaminput_glyphs.end()) return "";
    return glyph->second.c_str();
}

// Get a local path to a PNG file for the provided origin's glyph. 
const char* Steam_Controller::GetGlyphPNGForActionOrigin( EInputActionOrigin eOrigin, ESteamInputGlyphSize eSize, uint32 unFlags )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return GetGlyphForActionOrigin(eOrigin);
}

// Get a local path to a SVG file for the provided origin's glyph. 
const char* Steam_Controller::GetGlyphSVGForActionOrigin( EInputActionOrigin eOrigin, uint32 unFlags )
{
    PRINT_DEBUG_TODO();
    //TODO SteamInput005
    return "";
}

// Get a local path to an older, Big Picture Mode-style PNG file for a particular origin
const char* Steam_Controller::GetGlyphForActionOrigin_Legacy( EInputActionOrigin eOrigin )
{
    PRINT_DEBUG_ENTRY();
    return GetGlyphForActionOrigin(eOrigin);
}

// Returns the input type for a particular handle
ESteamInputType Steam_Controller::GetInputTypeForHandle( ControllerHandle_t controllerHandle )
{
    PRINT_DEBUG("%llu", controllerHandle);
    auto controller = controllers.find(controllerHandle);
    if (controller == controllers.end()) return k_ESteamInputType_Unknown;
    
    // Playstation
    if (settings->controller_settings.controller_type_override == "PS3") return k_ESteamInputType_PS3Controller;
    if (settings->controller_settings.controller_type_override == "PS4") return k_ESteamInputType_PS4Controller;
    if (settings->controller_settings.controller_type_override == "PS5") return k_ESteamInputType_PS5Controller;
    // Xbox
    if (settings->controller_settings.controller_type_override == "XBOX360") return k_ESteamInputType_XBox360Controller;
    if (settings->controller_settings.controller_type_override == "XBOXONE") return k_ESteamInputType_XBoxOneController;
    // Nintendo
    if (settings->controller_settings.controller_type_override == "SWITCH") return k_ESteamInputType_SwitchProController;

    // no override: use what SDL reports for the pad
    if (gbe_use_sdl) {
        switch (sdl_pad::get_type((int)controllerHandle - 1)) {
            case sdl_pad::TYPE_PS3: return k_ESteamInputType_PS3Controller;
            case sdl_pad::TYPE_PS4: return k_ESteamInputType_PS4Controller;
            case sdl_pad::TYPE_PS5: return k_ESteamInputType_PS5Controller;
            case sdl_pad::TYPE_XBOXONE: return k_ESteamInputType_XBoxOneController;
            case sdl_pad::TYPE_SWITCH: return k_ESteamInputType_SwitchProController;
            default: break;
        }
    }

    return k_ESteamInputType_XBox360Controller;
}

const char* Steam_Controller::GetStringForXboxOrigin( EXboxOrigin eOrigin )
{
    PRINT_DEBUG_TODO();
    return "";
}

const char* Steam_Controller::GetGlyphForXboxOrigin( EXboxOrigin eOrigin )
{
    PRINT_DEBUG_TODO();
    return "";
}

EControllerActionOrigin Steam_Controller::GetActionOriginFromXboxOrigin_( ControllerHandle_t controllerHandle, EXboxOrigin eOrigin )
{
    PRINT_DEBUG_TODO();
    return k_EControllerActionOrigin_None;
}

EInputActionOrigin Steam_Controller::GetActionOriginFromXboxOrigin( InputHandle_t inputHandle, EXboxOrigin eOrigin )
{
    PRINT_DEBUG("%llu %i", inputHandle, (int)eOrigin);
    if (eOrigin < 0 || eOrigin >= k_EXboxOrigin_Count) return k_EInputActionOrigin_None;
    // EXboxOrigin has the same order as the XBox360 block
    return gbe_translate_xbox360_origin(GetInputTypeForHandle(inputHandle),
        (EInputActionOrigin)((long)k_EInputActionOrigin_XBox360_A + (long)eOrigin),
        settings->controller_settings.back_as_touchpad);
}

EControllerActionOrigin Steam_Controller::TranslateActionOrigin( ESteamInputType eDestinationInputType, EControllerActionOrigin eSourceOrigin )
{
    PRINT_DEBUG_TODO();
    return k_EControllerActionOrigin_None;
}

EInputActionOrigin Steam_Controller::TranslateActionOrigin( ESteamInputType eDestinationInputType, EInputActionOrigin eSourceOrigin )
{
    PRINT_DEBUG("steaminput destinationinputtype %d sourceorigin %d", eDestinationInputType, eSourceOrigin );
 
    // sources are expected in the XBox360 layout (or already in the destination family)
    return gbe_translate_xbox360_origin(eDestinationInputType, gbe_origin_to_xbox360(eSourceOrigin), settings->controller_settings.back_as_touchpad);
}

bool Steam_Controller::GetControllerBindingRevision( ControllerHandle_t controllerHandle, int *pMajor, int *pMinor )
{
    PRINT_DEBUG_TODO();
    return false;
}

bool Steam_Controller::GetDeviceBindingRevision( InputHandle_t inputHandle, int *pMajor, int *pMinor )
{
    PRINT_DEBUG_TODO();
    return false;
}

uint32 Steam_Controller::GetRemotePlaySessionID( InputHandle_t inputHandle )
{
    PRINT_DEBUG_TODO();
    return 0;
}

// Get a bitmask of the Steam Input Configuration types opted in for the current session. Returns ESteamInputConfigurationEnableType values.?	
// Note: user can override the settings from the Steamworks Partner site so the returned values may not exactly match your default configuration
uint16 Steam_Controller::GetSessionInputConfigurationSettings()
{
    PRINT_DEBUG_TODO();
    return 0;
}

// Set the trigger effect for a DualSense controller
void Steam_Controller::SetDualSenseTriggerEffect( InputHandle_t inputHandle, const ScePadTriggerEffectParam *pParam )
{
    PRINT_DEBUG_TODO();
}

void Steam_Controller::RunCallbacks()
{
    if (!explicitly_call_run_frame) {
        RunFrame();
    }
}
