#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <string>
#include <vector>
#include <filesystem>

namespace sgt::host
{
inline constexpr const char* wheel_axes[]{"steering", "throttle", "brake", "clutch", "handbrake"};
inline constexpr const char* wheel_buttons[]{
    "confirm",    "back",   "shift_up",  "shift_down",       "camera",
    "rear_view",  "pause",  "menu_left", "menu_right",       "menu_down",
    "menu_up",    "gear_1", "gear_2",    "gear_3",           "gear_4",
    "gear_5",     "gear_6", "reverse",   "handbrake_button", "left_stick",
    "right_stick"};
inline constexpr unsigned wheel_bits[]{1, 2, 16, 2, 4, 32, 1024, 4096, 8192, 16384, 32768,
                                       0, 0, 0,  0, 0, 0,  0,    8,    256,  512};

struct WheelBinding
{
    std::string device;
    int index = -1, low = -32768, high = 32767;
    bool hat = false;
    std::string encode() const;
    static WheelBinding decode(const std::string&, bool axis);
};

struct WheelSettings
{
    bool enabled = false, force_feedback = true;
    float deadzone = .01f, linearity = 1, feedback_gain = .35f;
    std::array<WheelBinding, 5> axes;
    std::array<WheelBinding, 21> buttons;
};

const WheelSettings& wheel_settings();
void apply_wheel_settings(const WheelSettings&);
void parse_wheel_setting(WheelSettings&, const std::string& key, const std::string& value);
float calibrated_wheel_axis(const WheelBinding&, int value, bool steering);

class WheelInput
{
public:
    struct Device
    {
        SDL_Joystick* joystick;
        std::string key, name;
        SDL_Haptic* haptic = nullptr;
        int effect = -1;
        Uint64 next_feedback = 0;
        bool feedback_checked = false;
        std::vector<bool> buttons;
        std::vector<Uint8> hats;
        std::array<Uint16, 2> xbox_motors{};
        bool rumble_checked = false, haptic_rumble = false;
    };

    struct State
    {
        std::array<float, 5> axes{};
        std::array<bool, 5> present{};
        unsigned bits = 0;
        int gear = -2;
        bool shift_up = false, shift_down = false, handbrake_button = false;
        bool shift_up_bound = false, shift_down_bound = false, handbrake_button_bound = false;
        bool any_bound = false;
    };

private:
    std::vector<Device> devices_;
    bool focused_ = true, discover_ = true;
    void add(SDL_JoystickID);
    std::array<Uint16, 2> requested_motors_{};

public:
    explicit WheelInput(bool discover = true, SDL_JoystickID only = 0);
    ~WheelInput();
    WheelInput(const WheelInput&) = delete;
    WheelInput& operator=(const WheelInput&) = delete;
    void event(const SDL_Event&);
    State state() const;
    State state_for(const WheelSettings& settings, bool ignore_enabled = false) const;

    const std::vector<Device>& devices() const
    {
        return devices_;
    }

    std::string device_key(SDL_JoystickID) const;
    void feedback(float steer, float speed, float slip, float impact);
    void stop_constant_feedback();
    SDL_Joystick* rumble_wheel();
    bool set_xbox_motors(Uint16 low, Uint16 high);
    void refresh_xbox_motors();
    void stop_feedback();
};
class GameInput;
bool run_wheel_setup(SDL_Renderer*, GameInput&, const WheelSettings& initial,
                     const std::string& focus_control = {}, unsigned verify = 0);
} // namespace sgt::host
